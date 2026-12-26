/// @file
/// Lists every method that reports a \ref donner::DomError, with the exception that the DOM throws.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <ostream>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "donner/base/DomError.h"
#include "donner/base/Length.h"
#include "donner/base/Path.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGAnimateElement.h"
#include "donner/svg/SVGFEColorMatrixElement.h"
#include "donner/svg/SVGFEConvolveMatrixElement.h"
#include "donner/svg/SVGFEFuncRElement.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGLength.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/components/ClassComponent.h"

using testing::Eq;
using testing::HasSubstr;
using testing::IsEmpty;
using testing::Optional;
using testing::SizeIs;

namespace donner::svg {
namespace {

enum class DocumentKind { Parsed, Built };

std::ostream& operator<<(std::ostream& os, DocumentKind kind) {
  return os << (kind == DocumentKind::Parsed ? "Parsed" : "Built");
}

SVGDocument ParseDocument(std::string_view source) {
  ParseWarningSink warningSink = ParseWarningSink::Disabled();
  ParseResult<SVGDocument> result = parser::SVGParser::ParseSVG(source, warningSink);
  return std::move(result.result());
}

/// A group with an empty path, whose font size is zero, a text of three characters and an animation
/// that never begins.
SVGDocument MakeDocument(DocumentKind kind) {
  if (kind == DocumentKind::Parsed) {
    return ParseDocument(
        R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="g"><path id="p" font-size="0"/><text id="t">ABC</text><animate id="s" begin="indefinite"/></g></svg>)");
  }

  SVGDocument document;
  SVGGElement group = SVGGElement::Create(document);
  group.setId("g");
  document.svgElement().appendChild(group);
  SVGPathElement path = SVGPathElement::Create(document);
  path.setId("p");
  path.setAttribute("font-size", "0");
  group.appendChild(path);
  SVGTextElement text = SVGTextElement::Create(document);
  text.setId("t");
  text.setTextContent("ABC");
  group.appendChild(text);
  SVGAnimateElement animation = SVGAnimateElement::Create(document);
  animation.setId("s");
  animation.setAttribute("begin", "indefinite");
  group.appendChild(animation);
  return document;
}

/// Element names and attributes of the subtree.
std::string Describe(const SVGElement& element) {
  std::string result = "<" + element.tagName().toString();
  for (const xml::XMLQualifiedNameRef& name : element.attributes()) {
    result += " " + name.toString() + "=" + std::string(element.getAttribute(name).value());
  }
  result += ">";
  for (std::optional<SVGElement> child = element.firstChild(); child;
       child = child->nextSibling()) {
    result += Describe(*child);
  }
  return result + "</>";
}

/// The elements that the calls in the table use.
struct Fixture {
  explicit Fixture(DocumentKind kind) : document(MakeDocument(kind)) {}

  SVGElement group() { return document.querySelector("#g").value(); }
  SVGPathElement emptyPath() { return document.querySelector("#p")->cast<SVGPathElement>(); }
  SVGTextElement text() { return document.querySelector("#t")->cast<SVGTextElement>(); }
  SVGAnimateElement animation() { return document.querySelector("#s")->cast<SVGAnimateElement>(); }

  /// A path outside the document tree that is longer than the largest double.
  SVGPathElement tooLongPath() {
    SVGPathElement path = SVGPathElement::Create(document);
    path.setSpline(PathBuilder().moveTo({-1e308, 0}).lineTo({1e308, 0}).build());
    return path;
  }

  SVGDocument document;
};

template <typename T>
std::optional<DomError> ErrorOf(const Expected<T, DomError>& result) {
  return result.has_value() ? std::nullopt : std::make_optional(result.error());
}

struct ThrowingCall {
  std::string_view header;  // Refers to a string literal.
  std::string_view method;  // Refers to a string literal.
  DomErrorType type;
  std::optional<DomError> (*call)(Fixture& fixture);
};

/// An element of type \p ElementT outside the tree.
template <typename ElementT>
ElementT DetachedElement(Fixture& fixture) {
  SVGElement element = SVGElement::CreateElement(fixture.document, ElementT::Tag).value();
  return element.cast<ElementT>();
}

/// Same, with a list \p attribute that exceeds the document's default limit.
template <typename ElementT>
ElementT OversizedListElement(Fixture& fixture, std::string_view attribute) {
  ElementT element = DetachedElement<ElementT>(fixture);
  element.setAttribute(xml::XMLQualifiedNameRef(attribute), std::string(1024 * 1024, '1'));
  return element;
}

/// A list whose text exceeds the default limit. Its numbers have many digits, so it needs fewer.
std::vector<double> OversizedNumbers() {
  constexpr std::string_view kText = "-1.2345678901234567e-300";
  return std::vector<double>(1024 * 1024 / kText.size() + 1, -1.2345678901234567e-300);
}

std::ostream& operator<<(std::ostream& os, const ThrowingCall& call) {
  return os << call.header << " " << call.method << " " << call.type;
}

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

/// An element outside the tree with attributes that exceed the document's default limit.
SVGGraphicsElement OversizedElement(Fixture& fixture) {
  const std::string value(1024 * 1024, 'x');
  SVGGraphicsElement element = SVGGElement::Create(fixture.document);
  element.setAttribute("requiredExtensions", value);
  element.setAttribute("systemLanguage", value);
  element.setAttribute("class", value);
  return element;
}

std::vector<RcString> OversizedList() {
  return {RcString(std::string(1024 * 1024, 'x'))};
}

const ThrowingCall kThrowingCalls[] = {
    {"SVGGraphicsElement.h", "requiredExtensions", DomErrorType::OperationError,
     [](Fixture& f) { return ErrorOf(OversizedElement(f).requiredExtensions()); }},
    {"SVGGraphicsElement.h", "systemLanguage", DomErrorType::OperationError,
     [](Fixture& f) { return ErrorOf(OversizedElement(f).systemLanguage()); }},
    {"SVGGraphicsElement.h", "setRequiredExtensions", DomErrorType::OperationError,
     [](Fixture& f) {
       return ErrorOf(f.group().cast<SVGGElement>().setRequiredExtensions(OversizedList()));
     }},
    {"SVGGraphicsElement.h", "setSystemLanguage", DomErrorType::OperationError,
     [](Fixture& f) {
       return ErrorOf(f.group().cast<SVGGElement>().setSystemLanguage(OversizedList()));
     }},
    {"SVGTextContentElement.h", "getSubStringLength", DomErrorType::IndexSizeError,
     [](Fixture& f) { return ErrorOf(f.text().getSubStringLength(3, 0)); }},
    {"SVGTextContentElement.h", "getStartPositionOfChar", DomErrorType::IndexSizeError,
     [](Fixture& f) { return ErrorOf(f.text().getStartPositionOfChar(3)); }},
    {"SVGTextContentElement.h", "getEndPositionOfChar", DomErrorType::IndexSizeError,
     [](Fixture& f) { return ErrorOf(f.text().getEndPositionOfChar(3)); }},
    {"SVGTextContentElement.h", "getExtentOfChar", DomErrorType::IndexSizeError,
     [](Fixture& f) { return ErrorOf(f.text().getExtentOfChar(3)); }},
    {"SVGTextContentElement.h", "getRotationOfChar", DomErrorType::IndexSizeError,
     [](Fixture& f) { return ErrorOf(f.text().getRotationOfChar(3)); }},
    {"SVGTextContentElement.h", "selectSubString", DomErrorType::IndexSizeError,
     [](Fixture& f) { return ErrorOf(f.text().selectSubString(3, 0)); }},
    {"SVGGeometryElement.h", "getPointAtLength", DomErrorType::InvalidStateError,
     [](Fixture& f) { return ErrorOf(f.emptyPath().getPointAtLength(0)); }},
    {"SVGGeometryElement.h", "getPointAtLength", DomErrorType::TypeError,
     [](Fixture& f) { return ErrorOf(f.emptyPath().getPointAtLength(kNaN)); }},
    {"SVGPathElement.h", "getPathSegmentAtLength", DomErrorType::TypeError,
     [](Fixture& f) { return ErrorOf(f.emptyPath().getPathSegmentAtLength(kNaN)); }},
    {"SVGPathElement.h", "getPathSegmentAtLength", DomErrorType::InvalidStateError,
     [](Fixture& f) { return ErrorOf(f.tooLongPath().getPathSegmentAtLength(0)); }},
    {"SVGLength.h", "LengthToUserUnits", DomErrorType::NotSupportedError,
     [](Fixture& f) {
       return ErrorOf(
           LengthToUserUnits(f.tooLongPath(), Lengthd(1, Lengthd::Unit::Em), Lengthd::Extent::X));
     }},
    {"SVGLength.h", "ConvertLengthToUnit", DomErrorType::NotSupportedError,
     [](Fixture& f) {
       return ErrorOf(
           ConvertLengthToUnit(f.tooLongPath(), Lengthd(1), Lengthd::Unit::Em, Lengthd::Extent::X));
     }},
    {"SVGLength.h", "ConvertLengthToUnit", DomErrorType::OperationError,
     [](Fixture& f) {
       return ErrorOf(
           ConvertLengthToUnit(f.emptyPath(), Lengthd(1), Lengthd::Unit::Em, Lengthd::Extent::X));
     }},
    {"SVGElement.h", "CreateElement", DomErrorType::InvalidCharacterError,
     [](Fixture& f) { return ErrorOf(SVGElement::CreateElement(f.document, "a b")); }},
    {"SVGElement.h", "CreateElement", DomErrorType::NamespaceError,
     [](Fixture& f) { return ErrorOf(SVGElement::CreateElement(f.document, "xmlns")); }},
    {"SVGElement.h", "insertBefore", DomErrorType::HierarchyRequestError,
     [](Fixture& f) { return ErrorOf(f.group().insertBefore(f.group(), std::nullopt)); }},
    {"SVGElement.h", "insertBefore", DomErrorType::NotFoundError,
     [](Fixture& f) {
       return ErrorOf(f.text().insertBefore(DetachedElement<SVGGElement>(f), f.group()));
     }},
    {"SVGElement.h", "appendChild", DomErrorType::HierarchyRequestError,
     [](Fixture& f) { return ErrorOf(f.group().appendChild(f.group())); }},
    {"SVGElement.h", "replaceChild", DomErrorType::NotFoundError,
     [](Fixture& f) {
       return ErrorOf(f.text().replaceChild(DetachedElement<SVGGElement>(f), f.group()));
     }},
    {"SVGElement.h", "removeChild", DomErrorType::NotFoundError,
     [](Fixture& f) { return ErrorOf(f.text().removeChild(f.group())); }},
    {"SVGElement.h", "setAttribute", DomErrorType::InvalidCharacterError,
     [](Fixture& f) { return ErrorOf(f.group().setAttribute("a b", "v")); }},
    {"SVGElement.h", "setTextContent", DomErrorType::OperationError,
     [](Fixture& f) { return ErrorOf(f.group().setTextContent("text")); }},
    {"SVGElement.h", "classList", DomErrorType::OperationError,
     [](Fixture& f) { return ErrorOf(OversizedElement(f).classList()); }},
    {"SVGElement.h", "addClass", DomErrorType::SyntaxError,
     [](Fixture& f) { return ErrorOf(f.group().addClass("")); }},
    {"SVGElement.h", "addClass", DomErrorType::InvalidCharacterError,
     [](Fixture& f) { return ErrorOf(f.group().addClass("a b")); }},
    {"SVGElement.h", "addClass", DomErrorType::OperationError,
     [](Fixture& f) { return ErrorOf(OversizedElement(f).addClass("a")); }},
    {"SVGElement.h", "removeClass", DomErrorType::SyntaxError,
     [](Fixture& f) { return ErrorOf(f.group().removeClass("")); }},
    {"SVGElement.h", "removeClass", DomErrorType::InvalidCharacterError,
     [](Fixture& f) { return ErrorOf(f.group().removeClass("a b")); }},
    {"SVGElement.h", "removeClass", DomErrorType::OperationError,
     [](Fixture& f) { return ErrorOf(OversizedElement(f).removeClass("a")); }},
    {"SVGElement.h", "toggleClass", DomErrorType::SyntaxError,
     [](Fixture& f) { return ErrorOf(f.group().toggleClass("")); }},
    {"SVGElement.h", "toggleClass", DomErrorType::InvalidCharacterError,
     [](Fixture& f) { return ErrorOf(f.group().toggleClass("a b")); }},
    {"SVGElement.h", "toggleClass", DomErrorType::OperationError,
     [](Fixture& f) { return ErrorOf(OversizedElement(f).toggleClass("a")); }},
    {"SVGAnimationElement.h", "getStartTime", DomErrorType::InvalidStateError,
     [](Fixture& f) { return ErrorOf(f.animation().getStartTime()); }},
    {"SVGAnimationElement.h", "getSimpleDuration", DomErrorType::NotSupportedError,
     [](Fixture& f) { return ErrorOf(f.animation().getSimpleDuration()); }},
    {"SVGElement.h", "tryQuerySelector", DomErrorType::SyntaxError,
     [](Fixture& f) { return ErrorOf(f.group().tryQuerySelector("!")); }},
    {"SVGElement.h", "tryQuerySelectorAll", DomErrorType::SyntaxError,
     [](Fixture& f) { return ErrorOf(f.group().tryQuerySelectorAll("!")); }},
    {"SVGElement.h", "tryMatches", DomErrorType::SyntaxError,
     [](Fixture& f) { return ErrorOf(f.group().tryMatches("!")); }},
    {"SVGElement.h", "tryClosest", DomErrorType::SyntaxError,
     [](Fixture& f) { return ErrorOf(f.group().tryClosest("!")); }},
    {"SVGDocument.h", "tryQuerySelector", DomErrorType::SyntaxError,
     [](Fixture& f) { return ErrorOf(f.document.tryQuerySelector("!")); }},
    {"SVGDocument.h", "tryQuerySelectorAll", DomErrorType::SyntaxError,
     [](Fixture& f) { return ErrorOf(f.document.tryQuerySelectorAll("!")); }},
    {"SVGDocument.h", "setAttribute", DomErrorType::InvalidCharacterError,
     [](Fixture& f) {
       const SVGElement group = f.group();
       return f.document.withWriteAccess([&](SVGDocumentMutation& mutation) {
         return ErrorOf(mutation.setAttribute(group, "a b", "v"));
       });
     }},
    {"SVGDocument.h", "insertBefore", DomErrorType::HierarchyRequestError,
     [](Fixture& f) {
       const SVGElement group = f.group();
       return f.document.withWriteAccess([&](SVGDocumentMutation& mutation) {
         return ErrorOf(mutation.insertBefore(group, group, std::nullopt));
       });
     }},
    {"SVGDocument.h", "appendChild", DomErrorType::HierarchyRequestError,
     [](Fixture& f) {
       const SVGElement group = f.group();
       return f.document.withWriteAccess([&](SVGDocumentMutation& mutation) {
         return ErrorOf(mutation.appendChild(group, group));
       });
     }},
    {"SVGDocument.h", "replaceChild", DomErrorType::NotFoundError,
     [](Fixture& f) {
       const SVGElement text = f.text();
       const SVGElement group = f.group();
       const SVGElement detached = DetachedElement<SVGGElement>(f);
       return f.document.withWriteAccess([&](SVGDocumentMutation& mutation) {
         return ErrorOf(mutation.replaceChild(text, detached, group));
       });
     }},
    {"SVGDocument.h", "removeChild", DomErrorType::NotFoundError,
     [](Fixture& f) {
       const SVGElement text = f.text();
       const SVGElement group = f.group();
       return f.document.withWriteAccess([&](SVGDocumentMutation& mutation) {
         return ErrorOf(mutation.removeChild(text, group));
       });
     }},
    {"SVGFEColorMatrixElement.h", "values", DomErrorType::OperationError,
     [](Fixture& f) {
       return ErrorOf(OversizedListElement<SVGFEColorMatrixElement>(f, "values").values());
     }},
    {"SVGFEColorMatrixElement.h", "setValues", DomErrorType::OperationError,
     [](Fixture& f) {
       return ErrorOf(DetachedElement<SVGFEColorMatrixElement>(f).setValues(OversizedNumbers()));
     }},
    {"SVGFEColorMatrixElement.h", "setValues", DomErrorType::TypeError,
     [](Fixture& f) {
       return ErrorOf(DetachedElement<SVGFEColorMatrixElement>(f).setValues({1.0, kNaN}));
     }},
    {"SVGFEConvolveMatrixElement.h", "kernelMatrix", DomErrorType::OperationError,
     [](Fixture& f) {
       return ErrorOf(
           OversizedListElement<SVGFEConvolveMatrixElement>(f, "kernelMatrix").kernelMatrix());
     }},
    {"SVGFEConvolveMatrixElement.h", "setKernelMatrix", DomErrorType::OperationError,
     [](Fixture& f) {
       return ErrorOf(
           DetachedElement<SVGFEConvolveMatrixElement>(f).setKernelMatrix(OversizedNumbers()));
     }},
    {"SVGFEConvolveMatrixElement.h", "setKernelMatrix", DomErrorType::TypeError,
     [](Fixture& f) {
       return ErrorOf(DetachedElement<SVGFEConvolveMatrixElement>(f).setKernelMatrix({1.0, kNaN}));
     }},
    {"SVGComponentTransferFunctionElement.h", "tableValues", DomErrorType::OperationError,
     [](Fixture& f) {
       return ErrorOf(OversizedListElement<SVGFEFuncRElement>(f, "tableValues").tableValues());
     }},
    {"SVGComponentTransferFunctionElement.h", "setTableValues", DomErrorType::OperationError,
     [](Fixture& f) {
       return ErrorOf(DetachedElement<SVGFEFuncRElement>(f).setTableValues(OversizedNumbers()));
     }},
    {"SVGComponentTransferFunctionElement.h", "setTableValues", DomErrorType::TypeError,
     [](Fixture& f) {
       return ErrorOf(DetachedElement<SVGFEFuncRElement>(f).setTableValues({1.0, kNaN}));
     }},
};

class DomErrorsTest : public testing::TestWithParam<std::tuple<DocumentKind, ThrowingCall>> {};

TEST_P(DomErrorsTest, ReportsTheExceptionAndChangesNothing) {
  const auto& [kind, call] = GetParam();
  Fixture fixture(kind);
  const std::string treeBefore = Describe(fixture.document.svgElement());
  const std::string sourceBefore(fixture.document.source());
  ASSERT_THAT(treeBefore, HasSubstr("id=t"));

  const std::optional<DomError> error = call.call(fixture);

  ASSERT_THAT(error, Optional(testing::Field("type", &DomError::type, Eq(call.type))));
  EXPECT_THAT(std::string_view(error->message), testing::Not(IsEmpty()));
  EXPECT_THAT(Describe(fixture.document.svgElement()), Eq(treeBefore));
  EXPECT_THAT(std::string(fixture.document.source()), Eq(sourceBefore));
}

INSTANTIATE_TEST_SUITE_P(AllMethods, DomErrorsTest,
                         testing::Combine(testing::Values(DocumentKind::Parsed,
                                                          DocumentKind::Built),
                                          testing::ValuesIn(kThrowingCalls)));

/// Finds declarations that return `Expected<..., DomError>`, by header and method name. It cannot
/// notice a method that should report an error and does not, or a new overload of a listed name.
TEST(DomErrors, EveryMethodThatReturnsADomErrorIsInTheTable) {
  std::set<std::string> declared;
  const std::filesystem::path directory =
      std::filesystem::path(Runfiles::instance().Rlocation("donner/svg/SVGElement.h"))
          .parent_path();
  constexpr std::string_view kErrorType = "DomError";
  const std::regex declaration(R"(DomError\s*>\s+(\w+)\s*\()");
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    const std::string name = entry.path().filename().string();
    const bool internal = name == "SVGQuerySelector.h" || name == "FilterAttributes.h";
    if (entry.path().extension() != ".h" || internal) {
      continue;
    }
    std::ifstream file(entry.path());
    const std::string text((std::istreambuf_iterator<char>(file)),
                           std::istreambuf_iterator<char>());
    // Trying the expression at every character of the headers would be slow.
    for (std::size_t at = text.find(kErrorType); at != std::string::npos;
         at = text.find(kErrorType, at + 1)) {
      std::smatch match;
      if (std::regex_search(text.begin() + static_cast<std::ptrdiff_t>(at), text.end(), match,
                            declaration, std::regex_constants::match_continuous)) {
        declared.insert(name + " " + match[1].str());
      }
    }
  }

  std::set<std::string> listed;
  for (const ThrowingCall& call : kThrowingCalls) {
    listed.insert(std::string(call.header) + " " + std::string(call.method));
  }
  EXPECT_THAT(declared, Eq(listed));
}

class DomErrorsKindTest : public testing::TestWithParam<DocumentKind> {};

INSTANTIATE_TEST_SUITE_P(Kinds, DomErrorsKindTest,
                         testing::Values(DocumentKind::Parsed, DocumentKind::Built),
                         testing::PrintToStringParamName());

TEST_P(DomErrorsKindTest, SelectorsWithoutAMatchAreNotErrors) {
  Fixture fixture(GetParam());
  SVGElement group = fixture.group();

  EXPECT_THAT(group.tryQuerySelector("rect"), HoldsValue(Eq(std::nullopt)));
  EXPECT_THAT(group.tryQuerySelectorAll("rect"), HoldsValue(IsEmpty()));
  EXPECT_THAT(group.tryMatches("rect"), HoldsValue(false));
  EXPECT_THAT(group.tryClosest("rect"), HoldsValue(Eq(std::nullopt)));
  EXPECT_THAT(fixture.document.tryQuerySelector("rect"), HoldsValue(Eq(std::nullopt)));
  EXPECT_THAT(fixture.document.tryQuerySelectorAll("rect"), HoldsValue(IsEmpty()));
}

TEST_P(DomErrorsKindTest, SelectorsWithAMatchReturnIt) {
  Fixture fixture(GetParam());
  SVGElement group = fixture.group();
  const SVGElement text = fixture.text();

  EXPECT_THAT(group.tryQuerySelector("text"), HoldsValue(Optional(Eq(text))));
  EXPECT_THAT(group.tryQuerySelectorAll("*"), HoldsValue(SizeIs(3)));
  EXPECT_THAT(group.tryMatches("g"), HoldsValue(true));
  EXPECT_THAT(text.tryClosest("g"), HoldsValue(Optional(Eq(group))));
  EXPECT_THAT(fixture.document.tryQuerySelector("text"), HoldsValue(Optional(Eq(text))));
  EXPECT_THAT(fixture.document.tryQuerySelectorAll("*"), HoldsValue(SizeIs(4)));
}

TEST_P(DomErrorsKindTest, UncheckedSelectorMethodsFindNothingForAnInvalidSelector) {
  Fixture fixture(GetParam());
  SVGElement group = fixture.group();

  EXPECT_THAT(group.querySelector("!"), Eq(std::nullopt));
  EXPECT_THAT(group.querySelectorAll("!"), IsEmpty());
  EXPECT_THAT(group.matches("!"), Eq(false));
  EXPECT_THAT(group.closest("!"), Eq(std::nullopt));
  EXPECT_THAT(fixture.document.querySelector("!"), Eq(std::nullopt));
  EXPECT_THAT(fixture.document.querySelectorAll("!"), IsEmpty());
}

TEST(DomErrors, ExhaustedSelectorWorkLimit) {
  // Without a match, every choice of five of the nested groups is tried.
  constexpr int kDepth = 120;
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg">)";
  for (int i = 0; i < kDepth; ++i) {
    source += "<g>";
  }
  source += R"(<rect id="r"/>)";
  for (int i = 0; i < kDepth; ++i) {
    source += "</g>";
  }
  source += "</svg>";
  SVGDocument document = ParseDocument(source);
  const SVGElement rect = document.querySelector("#r").value();
  constexpr std::string_view kSelector = "nope g g g g g rect";

  // All selector methods share the check, and each call uses the whole limit, so test only two.
  EXPECT_THAT(document.tryQuerySelectorAll(kSelector), IsDomError(DomErrorType::OperationError));
  EXPECT_THAT(document.querySelectorAll(kSelector), IsEmpty());
  EXPECT_THAT(rect.tryMatches(kSelector), IsDomError(DomErrorType::OperationError));
  EXPECT_THAT(rect.matches(kSelector), Eq(false));
}

TEST_P(DomErrorsKindTest, SetAttributeRefusesNamesThatXmlCannotHold) {
  Fixture fixture(GetParam());
  SVGElement group = fixture.group();
  const std::string treeBefore = Describe(fixture.document.svgElement());
  const std::string sourceBefore(fixture.document.source());

  // The last two contain invalid UTF-8 and U+FFFF.
  for (const char* name :
       {"",     " ",   "a b", " a", "a ", "1a", "-a",   "a=",    "a/",    "a>",           "x><y",
        "a\"b", "a<b", "a&b", ":",  "a:", ":a", "a:1b", "a:b:c", "a\xC3", "a\xEF\xBF\xBF"}) {
    SCOPED_TRACE(name);
    EXPECT_THAT(group.setAttribute(name, "v"), IsDomError(DomErrorType::InvalidCharacterError));
  }
  EXPECT_THAT(group.setAttribute(xml::XMLQualifiedNameRef("a b", "c"), "v"),
              IsDomError(DomErrorType::InvalidCharacterError));
  EXPECT_THAT(group.setAttribute(std::string_view("a\0b", 3), "v"),
              IsDomError(DomErrorType::InvalidCharacterError));
  EXPECT_THAT(Describe(fixture.document.svgElement()), Eq(treeBefore));
  EXPECT_THAT(std::string(fixture.document.source()), Eq(sourceBefore));
}

TEST_P(DomErrorsKindTest, SetAttributeAcceptsXmlNames) {
  Fixture fixture(GetParam());
  SVGElement group = fixture.group();

  for (const char* name :
       {"a", "_a", "data-x.1", "A9", "fill", "xml:space", "xlink:href", "\xC3\xA9", "x\xC2\xB7"}) {
    SCOPED_TRACE(name);
    EXPECT_THAT(group.setAttribute(name, "v"), Succeeds());
    EXPECT_THAT(group.getAttribute(name), Optional(Eq("v")));
  }
  const xml::XMLQualifiedNameRef prefixed("xlink", "title");
  EXPECT_THAT(group.setAttribute(prefixed, "v"), Succeeds());
  EXPECT_THAT(group.getAttribute(prefixed), Optional(Eq("v")));
}

TEST_P(DomErrorsKindTest, SetAttributeStoresAValueThatDoesNotParse) {
  Fixture fixture(GetParam());
  SVGElement group = fixture.group();

  EXPECT_THAT(group.setAttribute("stroke-width", "wide"), Succeeds());
  EXPECT_THAT(group.getAttribute("stroke-width"), Optional(Eq("wide")));
}

/// Values that XML source cannot hold: control characters, invalid UTF-8 and U+FFFF.
constexpr std::string_view kValuesOutsideXml[] = {"a\x01", std::string_view("a\0b", 3), "\x1F",
                                                  "a\xC3", "\xEF\xBF\xBF"};

TEST(DomErrors, SetAttributeReportsAValueThatTheSourceCannotHold) {
  Fixture fixture(DocumentKind::Parsed);
  SVGElement group = fixture.group();
  ASSERT_THAT(group.setAttribute("title", "old"), Succeeds());
  const std::string treeBefore = Describe(fixture.document.svgElement());
  const std::string sourceBefore(fixture.document.source());

  for (const std::string_view value : kValuesOutsideXml) {
    SCOPED_TRACE(testing::PrintToString(value));
    // A new attribute, an existing one, and ones that are stored in other ways.
    for (const char* name : {"data-new", "title", "id", "class", "style", "fill", "xlink:href"}) {
      SCOPED_TRACE(name);
      EXPECT_THAT(group.setAttribute(name, value), IsDomError(DomErrorType::OperationError));
    }
    EXPECT_THAT(fixture.document.withWriteAccess([&](SVGDocumentMutation& mutation) {
      return mutation.setAttribute(group, "title", value);
    }),
                IsDomError(DomErrorType::OperationError));
  }
  EXPECT_THAT(Describe(fixture.document.svgElement()), Eq(treeBefore));
  EXPECT_THAT(std::string(fixture.document.source()), Eq(sourceBefore));
}

TEST(DomErrors, SetAttributeReportsARefusedValueThatTheTreeAlreadyHas) {
  Fixture fixture(DocumentKind::Parsed);
  SVGElement group = fixture.group();
  // Typed setter routes through setAttribute and refuses characters XML cannot hold.
  group.setClassName("a\x01");
  EXPECT_THAT(group.getAttribute("class"), Eq(std::nullopt));

  // Seed the unserializable value directly on the component to test the refusal path when the tree
  // already contains it.
  group.entityHandle().get_or_emplace<donner::components::AttributesComponent>().setAttribute(
      *group.entityHandle().registry(), xml::XMLQualifiedName("class"), RcString("a\x01"));
  group.entityHandle().get_or_emplace<components::ClassComponent>().className = "a\x01";
  ASSERT_THAT(group.getAttribute("class"), Optional(Eq("a\x01")));

  EXPECT_THAT(group.setAttribute("class", "a\x01"), IsDomError(DomErrorType::OperationError));
}

TEST(DomErrors, SetAttributeStoresAnyValueInADocumentWithoutSource) {
  Fixture fixture(DocumentKind::Built);
  SVGElement group = fixture.group();

  for (const std::string_view value : kValuesOutsideXml) {
    SCOPED_TRACE(testing::PrintToString(value));
    for (const char* name : {"title", "class", "fill"}) {
      SCOPED_TRACE(name);
      EXPECT_THAT(group.setAttribute(name, value), Succeeds());
      EXPECT_THAT(group.getAttribute(name), Optional(Eq(value)));
    }
  }
}

// An element that was inserted through the XML API is in the tree, but not in the source.
TEST(DomErrors, ElementOutsideTheSourceStoresAnyValue) {
  Fixture fixture(DocumentKind::Parsed);
  xml::XMLDocument xmlDocument = fixture.document.xmlDocument();
  xml::XMLNode node = xml::XMLNode::CreateElementNode(xmlDocument, "g");
  node.setAttribute("id", "added");
  xml::XMLNode::TryCast(fixture.group().entityHandle())->appendChild(node);
  SVGElement added = fixture.document.querySelector("#added").value();
  const std::string sourceBefore(fixture.document.source());

  EXPECT_THAT(added.setAttribute("title", "a\x01"), Succeeds());
  EXPECT_THAT(added.getAttribute("title"), Optional(Eq("a\x01")));
  EXPECT_THAT(added.addClass("b\x01"), Succeeds());
  EXPECT_THAT(added.getAttribute("class"), Optional(Eq("b\x01")));
  EXPECT_THAT(std::string(fixture.document.source()), Eq(sourceBefore));
}

TEST(DomErrors, RemoveClassReportsRemainingNamesThatTheSourceCannotHold) {
  Fixture fixture(DocumentKind::Parsed);
  SVGElement group = fixture.group();
  // Seed the unserializable value directly on the component to test removeClass preserving it.
  group.entityHandle().get_or_emplace<donner::components::AttributesComponent>().setAttribute(
      *group.entityHandle().registry(), xml::XMLQualifiedName("class"), RcString("a b\x01"));
  group.entityHandle().get_or_emplace<components::ClassComponent>().className = "a b\x01";

  EXPECT_THAT(group.removeClass("a"), IsDomError(DomErrorType::OperationError));
  EXPECT_THAT(group.getAttribute("class"), Optional(Eq("a b\x01")));
}

TEST(DomErrors, ClassMethodsReportANameThatTheSourceCannotHold) {
  Fixture fixture(DocumentKind::Parsed);
  SVGElement group = fixture.group();
  ASSERT_THAT(group.addClass("a"), Succeeds());
  const std::string sourceBefore(fixture.document.source());

  EXPECT_THAT(group.addClass("b\x01"), IsDomError(DomErrorType::OperationError));
  EXPECT_THAT(group.toggleClass("b\x01"), IsDomError(DomErrorType::OperationError));
  // Nothing has to be written.
  EXPECT_THAT(group.removeClass("b\x01"), Succeeds());
  EXPECT_THAT(group.toggleClass("b\x01", false), HoldsValue(false));

  EXPECT_THAT(group.getAttribute("class"), Optional(Eq("a")));
  EXPECT_THAT(std::string(fixture.document.source()), Eq(sourceBefore));
}

TEST_P(DomErrorsKindTest, SelectSubStringChecksTheRange) {
  Fixture fixture(GetParam());
  SVGTextElement text = fixture.text();
  constexpr std::size_t kHuge = std::numeric_limits<std::size_t>::max();

  EXPECT_THAT(text.selectSubString(0, 0), Succeeds());
  EXPECT_THAT(text.selectSubString(0, 2), Succeeds());
  EXPECT_THAT(text.selectSubString(2, 0), Succeeds());
  // SVG 2 refuses a range whose end is the number of characters.
  EXPECT_THAT(text.selectSubString(0, 3), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(text.selectSubString(2, 1), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(text.selectSubString(3, 0), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(text.selectSubString(1, kHuge), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(text.selectSubString(kHuge, 1), IsDomError(DomErrorType::IndexSizeError));
}

}  // namespace
}  // namespace donner::svg
