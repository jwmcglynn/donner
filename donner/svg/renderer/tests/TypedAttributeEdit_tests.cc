/// @file
/// A runtime `setAttribute` or `removeAttribute` of an element-specific attribute, such as a
/// marker's `refX` or a polyline's `points`, renders like a fresh parse of the edited markup, for
/// every element family, with and without a source store, before the first frame and after one.
#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/AllSVGElements.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGLinearGradientElement.h"
#include "donner/svg/SVGMarkerElement.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"

namespace donner::svg {
namespace {

using testing::ElementsAre;
using testing::Eq;
using testing::Field;
using testing::Gt;
using testing::Ne;
using testing::Optional;

constexpr int kCanvasSize = 16;

/// A 1x1 opaque red PNG and a 1x1 opaque blue PNG, as data URLs.
constexpr std::string_view kRedPixel =
    "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGP4z8AAAAMBAQDJ"
    "/pLvAAAAAElFTkSuQmCC";
constexpr std::string_view kBluePixel =
    "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGNgYPgPAAEDAQAI"
    "icLsAAAAAElFTkSuQmCC";

/// Whether the edited document keeps its source text.
enum class Source {
  Store,    //!< Parsed from text, so edits go through the source store.
  NoStore,  //!< Built from an XML tree that has no source text.
};

/// When the edit happens relative to rendering.
enum class Timing {
  FirstFrame,  //!< Before the document is ever drawn.
  Warm,        //!< After one draw, then drawn by a new renderer.
  Retained,    //!< Between two draws of the same renderer.
  Restyled,    //!< Between two draws of the same renderer, with a full restyle beside the edit.
};

std::ostream& operator<<(std::ostream& os, Source source) {
  return os << (source == Source::Store ? "Store" : "NoStore");
}

std::ostream& operator<<(std::ostream& os, Timing timing) {
  switch (timing) {
    case Timing::FirstFrame: return os << "FirstFrame";
    case Timing::Warm: return os << "Warm";
    case Timing::Retained: return os << "Retained";
    case Timing::Restyled: return os << "Restyled";
  }
  return os;
}

/// One edit: \c body is drawn, \c attribute of `#p` is set to \c value (or removed when it is
/// null), and the next frame must match a fresh parse of \c expected.
struct EditCase {
  const char* name;       //!< Label for the comparison outputs.
  std::string body;       //!< Document content before the edit.
  const char* attribute;  //!< Edited attribute of `#p`, with its namespace prefix if any.
  const char* value;      //!< New value, or nullptr to remove the attribute.
  std::string expected;   //!< Document content as authored with the edit.
  RendererBackendFeature feature = RendererBackendFeature::AsciiSnapshot;  //!< Required feature.
  bool needsFeature = false;  //!< Whether \c feature must be supported.
};

void PrintTo(const EditCase& value, std::ostream* os) {
  *os << value.name;
}

std::string Document(std::string_view body) {
  return "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' "
         "width='16' height='16'>" +
         std::string(body) + "</svg>";
}

/// Copies \p from, a node of a parsed document, and its subtree under \p parent of \p document.
void CopySubtree(xml::XMLDocument& document, xml::XMLNode parent, const xml::XMLNode& from) {
  std::optional<xml::XMLNode> copy;
  if (from.type() == xml::XMLNode::Type::Element) {
    copy = xml::XMLNode::CreateElementNode(document, from.tagName());
    for (const xml::XMLQualifiedNameRef& name : from.attributes()) {
      copy->setAttribute(name, std::string_view(*from.getAttribute(name)));
    }
  } else if (from.type() == xml::XMLNode::Type::Data) {
    copy = xml::XMLNode::CreateDataNode(document, *from.value());
  } else {
    return;
  }
  parent.appendChild(*copy);
  for (std::optional<xml::XMLNode> child = from.firstChild(); child; child = child->nextSibling()) {
    CopySubtree(document, *copy, *child);
  }
}

/// Parses \p body into a 16x16 document, keeping its source text or not. Reports a failure and
/// returns no document when the markup does not parse.
std::optional<SVGDocument> Parse(std::string_view body, Source source) {
  const std::string markup = Document(body);
  ParseWarningSink warnings;
  std::optional<SVGDocument> document;
  if (source == Source::Store) {
    auto result = parser::SVGParser::ParseSVG(markup, warnings);
    if (result.hasError()) {
      ADD_FAILURE() << "parse failed: " << result.error() << "\n" << markup;
      return std::nullopt;
    }
    document = std::move(result.result());
  } else {
    auto parsed = xml::XMLParser::Parse(markup);
    if (parsed.hasError()) {
      ADD_FAILURE() << "XML parse failed: " << parsed.error() << "\n" << markup;
      return std::nullopt;
    }
    xml::XMLDocument tree;
    for (std::optional<xml::XMLNode> child = parsed.result().root().firstChild(); child;
         child = child->nextSibling()) {
      CopySubtree(tree, tree.root(), *child);
    }
    auto result = parser::SVGParser::ParseXMLDocument(std::move(tree), warnings);
    if (result.hasError()) {
      ADD_FAILURE() << "parse failed: " << result.error() << "\n" << markup;
      return std::nullopt;
    }
    document = std::move(result.result());
  }
  EXPECT_THAT(document->hasSourceStore() ? Source::Store : Source::NoStore, Eq(source)) << markup;
  document->setCanvasSize(kCanvasSize, kCanvasSize);
  return document;
}

/// The attribute name \p attribute, split at its namespace prefix such as `xlink:` when present.
xml::XMLQualifiedName AttributeName(std::string_view attribute) {
  const std::size_t colon = attribute.find(':');
  return colon == std::string_view::npos
             ? xml::XMLQualifiedName(RcString(attribute))
             : xml::XMLQualifiedName(RcString(attribute.substr(0, colon)),
                                     RcString(attribute.substr(colon + 1)));
}

void ApplyEdit(SVGDocument& document, const EditCase& item) {
  std::optional<SVGElement> target = document.querySelector("#p");
  ASSERT_THAT(target, Optional(testing::_)) << item.name;
  if (item.value != nullptr) {
    target->setAttribute(AttributeName(item.attribute), item.value);
  } else {
    target->removeAttribute(AttributeName(item.attribute));
  }
}

/// Counts the pixels where \p actual differs from \p expected under the canonical identity
/// comparison, without reporting the difference as a failure.
int IdentityMismatchCount(const RendererBitmap& actual, const RendererBitmap& expected,
                          std::string_view label) {
  int mismatchedPixels = -1;
  testing::TestPartResultArray differences;
  {
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &differences);
    editor::tests::CompareBitmapToBitmap(
        actual, expected, label, editor::tests::PixelmatchIdentityParams(), &mismatchedPixels);
  }
  return mismatchedPixels;
}

class TypedAttributeEditTest : public testing::TestWithParam<std::tuple<EditCase, Source>> {};

// Each edit is checked at every timing against one fresh parse of the edited markup.
TEST_P(TypedAttributeEditTest, EditMatchesAFreshParse) {
  const auto& [item, source] = GetParam();
  if (item.needsFeature && !ActiveRendererSupportsFeature(item.feature)) {
    GTEST_SKIP() << "Feature disabled in this configuration";
  }

  std::optional<SVGDocument> fresh = Parse(item.expected, source);
  ASSERT_THAT(fresh, Optional(testing::_));
  const RendererBitmap expected = RenderDocumentWithActiveBackend(*fresh);
  {
    std::optional<SVGDocument> unedited = Parse(item.body, source);
    ASSERT_THAT(unedited, Optional(testing::_));
    ASSERT_THAT(IdentityMismatchCount(RenderDocumentWithActiveBackend(*unedited), expected,
                                      std::string(item.name) + "-premise"),
                Gt(0))
        << "the edit must change the rendering for this case to detect a stale attribute";
  }

  for (const Timing timing :
       {Timing::FirstFrame, Timing::Warm, Timing::Retained, Timing::Restyled}) {
    std::ostringstream label;
    label << item.name << "-" << source << "-" << timing;
    SCOPED_TRACE(label.str());
    std::optional<SVGDocument> document = Parse(item.body, source);
    ASSERT_THAT(document, Optional(testing::_));
    std::optional<RendererBitmap> actual;
    switch (timing) {
      case Timing::FirstFrame:
        ApplyEdit(*document, item);
        actual = RenderDocumentWithActiveBackend(*document);
        break;
      case Timing::Warm:
        (void)RenderDocumentWithActiveBackend(*document);
        ApplyEdit(*document, item);
        actual = RenderDocumentWithActiveBackend(*document);
        break;
      case Timing::Retained:
      case Timing::Restyled: {
        std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
        renderer->draw(*document);
        ApplyEdit(*document, item);
        if (timing == Timing::Restyled) {
          document->svgElement().setAttribute("class", "restyled");
        }
        renderer->draw(*document);
        actual = SnapshotActiveFrame(*renderer);
        break;
      }
    }
    editor::tests::CompareBitmapToBitmap(*actual, expected, label.str(),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// A marker on the start of a short diagonal path, with \p attributes on `<marker id="p">`.
std::string MarkerOf(std::string_view attributes) {
  return "<defs><marker id='p' markerUnits='userSpaceOnUse' " + std::string(attributes) +
         "><rect width='3' height='2' fill='red'/><rect width='1' height='4' fill='blue'/>"
         "</marker><marker id='q' viewBox='0 0 1 1'><rect width='1' height='1' fill='green'/>"
         "</marker></defs><path d='M6 6 L12 12' stroke='black' stroke-width='2' "
         "marker-start='url(#p)'/>";
}

/// A 16x16 rect filled with `<pattern id="p">`, which has \p attributes and draws two rects.
std::string PatternOf(std::string_view attributes) {
  return "<defs><pattern id='p' " + std::string(attributes) +
         "><rect width='3' height='3' fill='blue'/><rect x='3' y='3' width='1' height='1' "
         "fill='red'/></pattern><pattern id='q' patternUnits='userSpaceOnUse' width='5' "
         "height='5'><circle cx='2' cy='2' r='2' fill='green'/></pattern></defs>"
         "<rect x='1' y='1' width='14' height='14' fill='url(#p)'/>";
}

/// A rect filled with linear gradient `#p`, which has \p attributes.
std::string LinearOf(std::string_view attributes) {
  return "<defs><linearGradient id='p' " + std::string(attributes) +
         "><stop offset='0' stop-color='red'/><stop offset='1' stop-color='blue'/>"
         "</linearGradient><linearGradient id='q'><stop offset='0' stop-color='green'/>"
         "<stop offset='1' stop-color='yellow'/></linearGradient></defs>"
         "<rect x='2' y='2' width='12' height='12' fill='url(#p)'/>";
}

/// A rect filled with linear gradient `#p`, which has \p attributes and no stops of its own, so it
/// takes the stops of the gradient its `href` names: `#q` (green to yellow) or `#r` (blue to red).
std::string TemplateOf(std::string_view attributes) {
  return "<defs><linearGradient id='p' " + std::string(attributes) +
         "/><linearGradient id='q'><stop offset='0' stop-color='green'/><stop offset='1' "
         "stop-color='yellow'/></linearGradient><linearGradient id='r'><stop offset='0' "
         "stop-color='blue'/><stop offset='1' stop-color='red'/></linearGradient></defs>"
         "<rect x='2' y='2' width='12' height='12' fill='url(#p)'/>";
}

/// A 16x16 rect filled with `<pattern id="p">`, which has \p attributes and takes the others and
/// its content from a userSpaceOnUse template with a 6x6 tile.
std::string PatternTemplateOf(std::string_view attributes) {
  return "<defs><pattern id='t' patternUnits='userSpaceOnUse' width='6' height='6'>"
         "<rect width='3' height='3' fill='blue'/></pattern><pattern id='p' href='#t' " +
         std::string(attributes) + "/></defs><rect width='16' height='16' fill='url(#p)'/>";
}

/// A rect filled with linear gradient `#p`, which has \p attributes and takes the others from a
/// template whose vector covers a quarter of the rect in user space and repeats.
std::string RepeatingTemplateOf(std::string_view attributes) {
  return "<defs><linearGradient id='t' gradientUnits='userSpaceOnUse' x2='4' "
         "spreadMethod='repeat'><stop offset='0' stop-color='red'/><stop offset='1' "
         "stop-color='blue'/></linearGradient><linearGradient id='p' href='#t' " +
         std::string(attributes) + "/></defs><rect width='16' height='16' fill='url(#p)'/>";
}

/// A rect filled with radial gradient `#p`, which has \p attributes.
std::string RadialOf(std::string_view attributes) {
  return "<defs><radialGradient id='p' " + std::string(attributes) +
         "><stop offset='0' stop-color='red'/><stop offset='1' stop-color='blue'/>"
         "</radialGradient></defs><rect x='2' y='2' width='12' height='12' fill='url(#p)'/>";
}

/// A two-stop gradient whose second stop is `#p` with \p attributes.
std::string StopOf(std::string_view attributes) {
  return "<defs><linearGradient id='g'><stop offset='0' stop-color='red'/><stop id='p' " +
         std::string(attributes) +
         " stop-color='blue'/></linearGradient></defs>"
         "<rect x='2' y='2' width='12' height='12' fill='url(#g)'/>";
}

/// A rect masked by `<mask id="p">` with \p attributes.
std::string MaskOf(std::string_view attributes,
                   std::string_view content = "<rect width='16' height='16' fill='white'/>") {
  return "<defs><mask id='p' " + std::string(attributes) + ">" + std::string(content) +
         "</mask></defs><rect x='4' y='4' width='8' height='8' fill='blue' mask='url(#p)'/>";
}

/// A rect clipped by `<clipPath id="p">` with \p attributes.
std::string ClipOf(std::string_view attributes) {
  return "<defs><clipPath id='p' " + std::string(attributes) +
         "><rect x='0.25' y='0.25' width='6' height='6'/></clipPath></defs>"
         "<rect x='4' y='4' width='8' height='8' fill='blue' clip-path='url(#p)'/>";
}

/// A nested `<svg id="p">` with \p attributes, holding a red and a blue rect.
std::string NestedOf(std::string_view attributes) {
  return "<svg id='p' x='2' y='2' width='12' height='8' " + std::string(attributes) +
         "><rect width='10' height='10' fill='red'/><rect x='4' y='4' width='6' height='6' "
         "fill='blue'/></svg>";
}

/// An `<image id="p">` with \p attributes.
std::string ImageOf(std::string_view attributes) {
  return "<image id='p' x='2' y='2' width='12' height='8' " + std::string(attributes) + "/>";
}

/// A `<use>` of symbol `#p`, which has \p attributes and draws two rects.
std::string SymbolOf(std::string_view attributes) {
  return "<defs><symbol id='p' " + std::string(attributes) +
         "><rect width='10' height='10' fill='red'/><rect x='4' y='4' width='6' height='6' "
         "fill='blue'/></symbol></defs><use href='#p' x='1' y='1' width='14' height='8'/>";
}

/// `<text>` with `#p` being the element \p element, as authored in full.
std::string TextOf(std::string_view element) {
  return "<path id='a' d='M1 12 Q 8 0 15 12' fill='none'/><path id='b' d='M1 8 L 15 8' "
         "fill='none'/>" +
         std::string(element);
}

std::string Href(std::string_view url) {
  return "href='" + std::string(url) + "'";
}

std::vector<EditCase> EditCases() {
  constexpr RendererBackendFeature kText = RendererBackendFeature::Text;
  const std::string poly = "fill='none' stroke='black' stroke-width='2'";
  const std::string dashed =
      "d='M2 8 H14' stroke='black' stroke-width='3' stroke-dasharray='2 2' fill='none'";
  const auto text = [&](const char* name, const std::string& before, const char* attribute,
                        const char* value, const std::string& after) {
    return EditCase{name, TextOf(before), attribute, value, TextOf(after), kText, true};
  };
  const std::string glyphs = "font-size='6'";
  // Mask content that covers the top half of the masked rect's bounding box in its units, and
  // almost nothing of it in user space.
  constexpr std::string_view kHalfMask = "<rect width='1' height='0.5' fill='white'/>";
  return {
      // Shapes.
      {"polyline-points", "<polyline id='p' points='2 2 14 2 14 14' " + poly + "/>", "points",
       "2 14 14 14 14 2", "<polyline points='2 14 14 14 14 2' " + poly + "/>"},
      {"polyline-remove-points", "<polyline id='p' points='2 2 14 2 14 14' " + poly + "/>",
       "points", nullptr, "<polyline " + poly + "/>"},
      {"polygon-points", "<polygon id='p' points='2 2 14 2 8 14' fill='blue'/>", "points",
       "2 14 14 14 8 2", "<polygon points='2 14 14 14 8 2' fill='blue'/>"},
      {"polygon-invalid-points", "<polygon id='p' points='2 2 14 2 8 14' fill='blue'/>", "points",
       "wide", "<polygon fill='blue'/>"},
      {"path-length", "<path id='p' " + dashed + " pathLength='24'/>", "pathLength", "6",
       "<path " + dashed + " pathLength='6'/>"},
      {"path-length-remove", "<path id='p' " + dashed + " pathLength='24'/>", "pathLength", nullptr,
       "<path " + dashed + "/>"},
      {"path-length-invalid", "<path id='p' " + dashed + " pathLength='24'/>", "pathLength", "long",
       "<path " + dashed + "/>"},
      // Markers.
      {"marker-ref-x", MarkerOf("markerWidth='4' markerHeight='4'"), "refX", "2",
       MarkerOf("markerWidth='4' markerHeight='4' refX='2'")},
      {"marker-ref-y-keyword", MarkerOf("markerWidth='4' markerHeight='4'"), "refY", "bottom",
       MarkerOf("markerWidth='4' markerHeight='4' refY='bottom'")},
      {"marker-remove-ref-x", MarkerOf("markerWidth='4' markerHeight='4' refX='2'"), "refX",
       nullptr, MarkerOf("markerWidth='4' markerHeight='4'")},
      {"marker-width", MarkerOf("markerWidth='4' markerHeight='4'"), "markerWidth", "2",
       MarkerOf("markerWidth='2' markerHeight='4'")},
      {"marker-remove-height", MarkerOf("markerWidth='4' markerHeight='1'"), "markerHeight",
       nullptr, MarkerOf("markerWidth='4'")},
      {"marker-invalid-width", MarkerOf("markerWidth='1' markerHeight='4'"), "markerWidth", "wide",
       MarkerOf("markerHeight='4'")},
      {"marker-orient", MarkerOf("markerWidth='4' markerHeight='4'"), "orient", "auto",
       MarkerOf("markerWidth='4' markerHeight='4' orient='auto'")},
      {"marker-remove-orient", MarkerOf("markerWidth='4' markerHeight='4' orient='90'"), "orient",
       nullptr, MarkerOf("markerWidth='4' markerHeight='4'")},
      {"marker-units",
       "<defs><marker id='p' markerWidth='2' markerHeight='2' markerUnits='userSpaceOnUse'>"
       "<rect width='2' height='2' fill='red'/></marker></defs><path d='M6 6 L12 12' "
       "stroke='black' stroke-width='2' marker-start='url(#p)'/>",
       "markerUnits", "strokeWidth",
       "<defs><marker markerWidth='2' markerHeight='2' markerUnits='strokeWidth' id='m'>"
       "<rect width='2' height='2' fill='red'/></marker></defs><path d='M6 6 L12 12' "
       "stroke='black' stroke-width='2' marker-start='url(#m)'/>"},
      {"marker-remove-units",
       "<defs><marker id='p' markerWidth='2' markerHeight='2' markerUnits='userSpaceOnUse'>"
       "<rect width='2' height='2' fill='red'/></marker></defs><path d='M6 6 L12 12' "
       "stroke='black' stroke-width='2' marker-start='url(#p)'/>",
       "markerUnits", nullptr,
       "<defs><marker markerWidth='2' markerHeight='2' id='m'>"
       "<rect width='2' height='2' fill='red'/></marker></defs><path d='M6 6 L12 12' "
       "stroke='black' stroke-width='2' marker-start='url(#m)'/>"},
      {"marker-invalid-orient", MarkerOf("markerWidth='4' markerHeight='4' orient='90'"), "orient",
       "sideways", MarkerOf("markerWidth='4' markerHeight='4'")},
      {"marker-view-box", MarkerOf("markerWidth='4' markerHeight='4'"), "viewBox", "0 0 8 8",
       MarkerOf("markerWidth='4' markerHeight='4' viewBox='0 0 8 8'")},
      {"marker-remove-view-box", MarkerOf("markerWidth='4' markerHeight='4' viewBox='0 0 8 8'"),
       "viewBox", nullptr, MarkerOf("markerWidth='4' markerHeight='4'")},
      {"marker-aspect-ratio", MarkerOf("markerWidth='6' markerHeight='3' viewBox='0 0 3 3'"),
       "preserveAspectRatio", "none",
       MarkerOf("markerWidth='6' markerHeight='3' viewBox='0 0 3 3' preserveAspectRatio='none'")},
      {"marker-remove-aspect-ratio",
       MarkerOf("markerWidth='6' markerHeight='3' viewBox='0 0 3 3' preserveAspectRatio='none'"),
       "preserveAspectRatio", nullptr,
       MarkerOf("markerWidth='6' markerHeight='3' viewBox='0 0 3 3'")},
      {"marker-invalid-aspect-ratio",
       MarkerOf("markerWidth='6' markerHeight='3' viewBox='0 0 3 3' preserveAspectRatio='none'"),
       "preserveAspectRatio", "sideways",
       MarkerOf("markerWidth='6' markerHeight='3' viewBox='0 0 3 3'")},
      // Patterns.
      {"pattern-width", PatternOf("patternUnits='userSpaceOnUse' width='4' height='4'"), "width",
       "6", PatternOf("patternUnits='userSpaceOnUse' width='6' height='4'")},
      {"pattern-x", PatternOf("patternUnits='userSpaceOnUse' width='4' height='4'"), "x", "2",
       PatternOf("patternUnits='userSpaceOnUse' width='4' height='4' x='2'")},
      {"pattern-remove-y", PatternOf("patternUnits='userSpaceOnUse' width='4' height='4' y='1'"),
       "y", nullptr, PatternOf("patternUnits='userSpaceOnUse' width='4' height='4'")},
      {"pattern-remove-height", PatternOf("patternUnits='userSpaceOnUse' width='4' height='4'"),
       "height", nullptr, PatternOf("patternUnits='userSpaceOnUse' width='4'")},
      {"pattern-invalid-width", PatternOf("patternUnits='userSpaceOnUse' width='4' height='4'"),
       "width", "wide", PatternOf("patternUnits='userSpaceOnUse' height='4'")},
      {"pattern-units", PatternOf("patternUnits='userSpaceOnUse' width='.5' height='.5'"),
       "patternUnits", "objectBoundingBox", PatternOf("width='.5' height='.5'")},
      {"pattern-remove-units", PatternOf("patternUnits='userSpaceOnUse' width='.5' height='.5'"),
       "patternUnits", nullptr, PatternOf("width='.5' height='.5'")},
      {"pattern-content-units", PatternOf("patternUnits='userSpaceOnUse' width='8' height='8'"),
       "patternContentUnits", "objectBoundingBox",
       PatternOf("patternUnits='userSpaceOnUse' width='8' height='8' "
                 "patternContentUnits='objectBoundingBox'")},
      {"pattern-remove-content-units",
       PatternOf("patternUnits='userSpaceOnUse' width='8' height='8' "
                 "patternContentUnits='objectBoundingBox'"),
       "patternContentUnits", nullptr,
       PatternOf("patternUnits='userSpaceOnUse' width='8' height='8'")},
      {"pattern-remove-width-template", PatternTemplateOf("width='4'"), "width", nullptr,
       PatternTemplateOf("")},
      {"pattern-remove-units-template", PatternTemplateOf("patternUnits='objectBoundingBox'"),
       "patternUnits", nullptr, PatternTemplateOf("")},
      {"gradient-remove-units-template", RepeatingTemplateOf("gradientUnits='objectBoundingBox'"),
       "gradientUnits", nullptr, RepeatingTemplateOf("")},
      {"gradient-remove-spread-template", RepeatingTemplateOf("spreadMethod='pad'"), "spreadMethod",
       nullptr, RepeatingTemplateOf("")},
      {"pattern-transform", PatternOf("patternUnits='userSpaceOnUse' width='4' height='4'"),
       "patternTransform", "rotate(45)",
       PatternOf("patternUnits='userSpaceOnUse' width='4' height='4' "
                 "patternTransform='rotate(45)'")},
      {"pattern-view-box", PatternOf("patternUnits='userSpaceOnUse' width='4' height='4'"),
       "viewBox", "0 0 8 8",
       PatternOf("patternUnits='userSpaceOnUse' width='4' height='4' viewBox='0 0 8 8'")},
      {"pattern-aspect-ratio",
       PatternOf("patternUnits='userSpaceOnUse' width='8' height='4' viewBox='0 0 4 4'"),
       "preserveAspectRatio", "none",
       PatternOf("patternUnits='userSpaceOnUse' width='8' height='4' viewBox='0 0 4 4' "
                 "preserveAspectRatio='none'")},
      {"pattern-href", PatternOf(""), "href", "#q", PatternOf(Href("#q"))},
      {"pattern-xlink-href", PatternOf(""), "xlink:href", "#q", PatternOf("xlink:href='#q'")},
      {"pattern-remove-href", PatternOf(Href("#q")), "href", nullptr, PatternOf("")},
      // Gradients.
      {"linear-x2", LinearOf(""), "x2", "0.25", LinearOf("x2='0.25'")},
      {"linear-remove-y2", LinearOf("y2='1'"), "y2", nullptr, LinearOf("")},
      {"linear-invalid-x1", LinearOf("x1='0.5'"), "x1", "left", LinearOf("")},
      {"linear-units", LinearOf("x1='2' x2='6'"), "gradientUnits", "userSpaceOnUse",
       LinearOf("x1='2' x2='6' gradientUnits='userSpaceOnUse'")},
      {"linear-remove-units", LinearOf("x1='2' x2='6' gradientUnits='userSpaceOnUse'"),
       "gradientUnits", nullptr, LinearOf("x1='2' x2='6'")},
      {"linear-spread", LinearOf("x2='0.25'"), "spreadMethod", "reflect",
       LinearOf("x2='0.25' spreadMethod='reflect'")},
      {"linear-remove-spread", LinearOf("x2='0.25' spreadMethod='repeat'"), "spreadMethod", nullptr,
       LinearOf("x2='0.25'")},
      {"linear-href", TemplateOf(""), "href", "#q", TemplateOf(Href("#q"))},
      {"linear-remove-href", TemplateOf(Href("#q")), "href", nullptr, TemplateOf("")},
      {"linear-retarget-href", TemplateOf(Href("#q")), "href", "#r", TemplateOf(Href("#r"))},
      {"linear-transform", LinearOf(""), "gradientTransform", "rotate(90 .5 .5)",
       LinearOf("gradientTransform='rotate(90 .5 .5)'")},
      {"radial-r", RadialOf(""), "r", "0.25", RadialOf("r='0.25'")},
      {"radial-cx", RadialOf(""), "cx", "0.25", RadialOf("cx='0.25'")},
      {"radial-remove-fx", RadialOf("fx='0.25'"), "fx", nullptr, RadialOf("")},
      {"radial-fr", RadialOf(""), "fr", "0.25", RadialOf("fr='0.25'")},
      {"stop-offset", StopOf("offset='1'"), "offset", "0.5", StopOf("offset='0.5'")},
      {"stop-remove-offset", StopOf("offset='0.5'"), "offset", nullptr, StopOf("")},
      // Masks.
      {"mask-width", MaskOf("maskUnits='userSpaceOnUse' x='0' y='0' width='16' height='16'"),
       "width", "8", MaskOf("maskUnits='userSpaceOnUse' x='0' y='0' width='8' height='16'")},
      {"mask-x", MaskOf("maskUnits='userSpaceOnUse' x='0' y='0' width='16' height='16'"), "x", "6",
       MaskOf("maskUnits='userSpaceOnUse' x='6' y='0' width='16' height='16'")},
      {"mask-remove-height", MaskOf("height='0.5'"), "height", nullptr, MaskOf("")},
      {"mask-units", MaskOf("x='0' y='0' width='.5' height='.5'"), "maskUnits", "userSpaceOnUse",
       MaskOf("x='0' y='0' width='.5' height='.5' maskUnits='userSpaceOnUse'")},
      {"mask-remove-units", MaskOf("maskUnits='userSpaceOnUse' x='0' y='0' width='.5' height='.5'"),
       "maskUnits", nullptr, MaskOf("x='0' y='0' width='.5' height='.5'")},
      {"mask-content-units", MaskOf("", kHalfMask), "maskContentUnits", "objectBoundingBox",
       MaskOf("maskContentUnits='objectBoundingBox'", kHalfMask)},
      {"mask-remove-content-units", MaskOf("maskContentUnits='objectBoundingBox'", kHalfMask),
       "maskContentUnits", nullptr, MaskOf("", kHalfMask)},
      // Clip paths.
      {"clip-units", ClipOf(""), "clipPathUnits", "objectBoundingBox",
       ClipOf("clipPathUnits='objectBoundingBox'")},
      {"clip-remove-units", ClipOf("clipPathUnits='objectBoundingBox'"), "clipPathUnits", nullptr,
       ClipOf("")},
      // Nested viewports and symbols.
      {"nested-view-box", NestedOf(""), "viewBox", "0 0 20 20", NestedOf("viewBox='0 0 20 20'")},
      {"nested-remove-view-box", NestedOf("viewBox='0 0 20 20'"), "viewBox", nullptr, NestedOf("")},
      {"nested-x", NestedOf(""), "x", "4",
       "<svg x='4' y='2' width='12' height='8'><rect "
       "width='10' height='10' fill='red'/><rect x='4' y='4' width='6' height='6' fill='blue'/>"
       "</svg>"},
      {"nested-width", NestedOf(""), "width", "6",
       "<svg x='2' y='2' width='6' height='8'><rect "
       "width='10' height='10' fill='red'/><rect x='4' y='4' width='6' height='6' fill='blue'/>"
       "</svg>"},
      {"nested-x-rotated", "<g transform='rotate(20 8 8)'>" + NestedOf("") + "</g>", "x", "4",
       "<g transform='rotate(20 8 8)'><svg x='4' y='2' width='12' height='8'><rect "
       "width='10' height='10' fill='red'/><rect x='4' y='4' width='6' height='6' fill='blue'/>"
       "</svg></g>"},
      {"nested-aspect-ratio", NestedOf("viewBox='0 0 10 10'"), "preserveAspectRatio", "none",
       NestedOf("viewBox='0 0 10 10' preserveAspectRatio='none'")},
      {"symbol-view-box", SymbolOf(""), "viewBox", "0 0 20 20", SymbolOf("viewBox='0 0 20 20'")},
      {"symbol-aspect-ratio", SymbolOf("viewBox='0 0 10 10'"), "preserveAspectRatio", "none",
       SymbolOf("viewBox='0 0 10 10' preserveAspectRatio='none'")},
      {"symbol-ref-x", SymbolOf("viewBox='0 0 10 10'"), "refX", "4",
       SymbolOf("viewBox='0 0 10 10' refX='4'")},
      // Images.
      {"image-href", ImageOf(Href(kRedPixel)), "href", kBluePixel.data(),
       ImageOf(Href(kBluePixel))},
      {"image-remove-href", ImageOf(Href(kRedPixel)), "href", nullptr, ImageOf("")},
      {"image-aspect-ratio", ImageOf(Href(kRedPixel)), "preserveAspectRatio", "none",
       ImageOf(Href(kRedPixel) + " preserveAspectRatio='none'")},
      {"image-remove-aspect-ratio", ImageOf(Href(kRedPixel) + " preserveAspectRatio='none'"),
       "preserveAspectRatio", nullptr, ImageOf(Href(kRedPixel))},
      {"image-invalid-aspect-ratio", ImageOf(Href(kRedPixel) + " preserveAspectRatio='none'"),
       "preserveAspectRatio", "sideways", ImageOf(Href(kRedPixel))},
      // Text.
      text("text-x", "<text id='p' x='1' y='12' " + glyphs + ">Ab</text>", "x", "6",
           "<text x='6' y='12' " + glyphs + ">Ab</text>"),
      text("text-dx", "<text id='p' x='1' y='12' " + glyphs + ">Ab</text>", "dx", "0 4",
           "<text x='1' y='12' dx='0 4' " + glyphs + ">Ab</text>"),
      text("text-remove-rotate", "<text id='p' x='4' y='12' rotate='45' " + glyphs + ">Ab</text>",
           "rotate", nullptr, "<text x='4' y='12' " + glyphs + ">Ab</text>"),
      text("text-length", "<text id='p' x='1' y='12' " + glyphs + ">Ab</text>", "textLength", "14",
           "<text x='1' y='12' textLength='14' " + glyphs + ">Ab</text>"),
      text("text-length-adjust",
           "<text id='p' x='1' y='12' textLength='14' " + glyphs + ">Ab</text>", "lengthAdjust",
           "spacingAndGlyphs",
           "<text x='1' y='12' textLength='14' lengthAdjust='spacingAndGlyphs' " + glyphs +
               ">Ab</text>"),
      text("text-remove-length",
           "<text id='p' x='1' y='12' textLength='14' " + glyphs + ">Ab</text>", "textLength",
           nullptr, "<text x='1' y='12' " + glyphs + ">Ab</text>"),
      text("text-remove-length-adjust",
           "<text id='p' x='1' y='12' textLength='14' lengthAdjust='spacingAndGlyphs' " + glyphs +
               ">Ab</text>",
           "lengthAdjust", nullptr, "<text x='1' y='12' textLength='14' " + glyphs + ">Ab</text>"),
      text("tspan-length-adjust",
           "<text x='1' y='12' " + glyphs + ">A<tspan id='p' textLength='8'>bc</tspan></text>",
           "lengthAdjust", "spacingAndGlyphs",
           "<text x='1' y='12' " + glyphs +
               ">A<tspan textLength='8' lengthAdjust='spacingAndGlyphs'>bc</tspan></text>"),
      text("tspan-dy", "<text x='1' y='10' " + glyphs + ">A<tspan id='p'>b</tspan></text>", "dy",
           "4", "<text x='1' y='10' " + glyphs + ">A<tspan dy='4'>b</tspan></text>"),
      text("text-path-href",
           "<text " + glyphs + "><textPath id='p' href='#a'>Text on</textPath></text>", "href",
           "#b", "<text " + glyphs + "><textPath href='#b'>Text on</textPath></text>"),
      text("text-path-remove-href",
           "<text " + glyphs + "><textPath id='p' href='#a'>Text on</textPath></text>", "href",
           nullptr, "<text " + glyphs + "><textPath>Text on</textPath></text>"),
      text("text-path-start-offset",
           "<text " + glyphs + "><textPath id='p' href='#a'>Text on</textPath></text>",
           "startOffset", "6",
           "<text " + glyphs + "><textPath href='#a' startOffset='6'>Text on</textPath></text>"),
      text("text-path-remove-start-offset",
           "<text " + glyphs +
               "><textPath id='p' href='#a' startOffset='6'>Text on</textPath>"
               "</text>",
           "startOffset", nullptr,
           "<text " + glyphs + "><textPath href='#a'>Text on</textPath></text>"),
      text("text-path-side",
           "<text " + glyphs + "><textPath id='p' href='#a'>Text on</textPath></text>", "side",
           "right",
           "<text " + glyphs + "><textPath href='#a' side='right'>Text on</textPath></text>"),
      text("text-path-remove-side",
           "<text " + glyphs + "><textPath id='p' href='#a' side='right'>Text on</textPath></text>",
           "side", nullptr, "<text " + glyphs + "><textPath href='#a'>Text on</textPath></text>"),
      text("text-path-method",
           "<text " + glyphs + "><textPath id='p' href='#a'>Text on</textPath></text>", "method",
           "stretch",
           "<text " + glyphs + "><textPath href='#a' method='stretch'>Text on</textPath></text>"),
      text("text-path-remove-method",
           "<text " + glyphs +
               "><textPath id='p' href='#a' method='stretch'>Text on</textPath></text>",
           "method", nullptr, "<text " + glyphs + "><textPath href='#a'>Text on</textPath></text>"),
      text("text-path-length-adjust",
           "<text " + glyphs +
               "><textPath id='p' href='#a' textLength='12'>Text on</textPath></text>",
           "lengthAdjust", "spacingAndGlyphs",
           "<text " + glyphs +
               "><textPath href='#a' textLength='12' lengthAdjust='spacingAndGlyphs'>Text on"
               "</textPath></text>"),
      text("text-path-path",
           "<text " + glyphs + "><textPath id='p' href='#a'>Text on</textPath></text>", "path",
           "M1 4 L 15 4",
           "<text " + glyphs + "><textPath href='#a' path='M1 4 L 15 4'>Text on</textPath></text>"),
      text("text-path-remove-path",
           "<text " + glyphs +
               "><textPath id='p' href='#a' path='M1 4 L 15 4'>Text on</textPath>"
               "</text>",
           "path", nullptr, "<text " + glyphs + "><textPath href='#a'>Text on</textPath></text>"),
  };
}

/// Edits that set a presentation attribute to a value that does not parse. SVG 2 section 4.2 then
/// uses the initial value, so the previous value must not stay in effect.
std::vector<EditCase> InvalidValueCases() {
  const auto edit = [](const char* name, std::string_view before, std::string_view after,
                       const char* attribute, const char* oldValue, const char* newValue) {
    const auto body = [&](const char* value) {
      return std::string(before) + " " + attribute + "='" + value + "'" + std::string(after);
    };
    return EditCase{name, body(oldValue), attribute, newValue, body(newValue)};
  };
  const auto filter = [&](const char* name, const std::string& primitive, const char* attribute,
                          const char* oldValue, const char* newValue) {
    EditCase result =
        edit(name, "<filter id='f' color-interpolation-filters='sRGB'><" + primitive,
             "/></filter><rect x='4' y='4' width='8' height='8' fill='red' filter='url(#f)'/>",
             attribute, oldValue, newValue);
    result.feature = RendererBackendFeature::FilterEffects;
    result.needsFeature = true;
    return result;
  };
  const std::string_view symbol =
      "<defs><symbol id='s' viewBox='0 0 8 8'><rect width='8' height='8' fill='red'/></symbol>"
      "</defs><use id='p' href='#s' height='8'";
  return {
      edit("rect-width", "<rect id='p' height='8'", "/>", "width", "8", "abc"),
      edit("rect-width-variable", "<g style='--w: 8px'><rect id='p' height='8'", "/></g>", "width",
           "var(--w)", "var(1)"),
      edit("rect-x", "<rect id='p' width='8' height='8'", "/>", "x", "8", "abc"),
      edit("circle-r", "<circle id='p' cx='8' cy='8'", "/>", "r", "8", "abc"),
      edit("ellipse-rx", "<ellipse id='p' cx='8' cy='8' ry='8'", "/>", "rx", "4", "abc"),
      edit("nested-svg-width", "<svg id='p' height='16'", "><rect width='16' height='16'/></svg>",
           "width", "8", "abc"),
      edit("use-width", symbol, "/>", "width", "8", "abc"),
      edit("use-width-variable", symbol, "/>", "width", "8", "var(1)"),
      edit("use-x", "<defs><rect id='r' width='8' height='8'/></defs><use id='p' href='#r'", "/>",
           "x", "8", "abc"),
      edit("transform", "<rect id='p' width='8' height='8'", "/>", "transform", "translate(8 8)",
           "abc"),
      edit("display", "<rect id='p' width='8' height='8'", "/>", "display", "none", "abc"),
      edit("fill", "<rect id='p' width='8' height='8'", "/>", "fill", "none", "abc def"),
      edit("opacity", "<rect id='p' width='8' height='8'", "/>", "opacity", "0", "abc"),
      edit("visibility", "<rect id='p' width='8' height='8'", "/>", "visibility", "hidden", "abc"),
      edit("inherited-fill", "<g fill='red'><rect id='p' width='8' height='8'", "/></g>", "fill",
           "blue", "abc def"),
      edit("inherited-stroke-width",
           "<g stroke='red' stroke-width='6'><rect id='p' x='4' y='4' width='8' height='8'",
           "/></g>", "stroke-width", "2", "-2"),
      edit("inherited-fill-with-style",
           "<g fill='red'><rect id='p' style='stroke: lime' width='8' height='8'", "/></g>", "fill",
           "blue", "red !important"),
      edit("path-d", "<path id='p' fill='blue'", "/>", "d", "M0 0H8V8H0Z", "none 4"),
      edit("nested-svg-overflow", "<svg id='p' width='8' height='8'",
           "><rect width='16' height='16'/></svg>", "overflow", "hidden", "abc"),
      edit("gradient-transform", "<linearGradient id='p'",
           "><stop stop-color='red'/><stop offset='1' stop-color='blue'/></linearGradient>"
           "<rect width='16' height='16' fill='url(#p)'/>",
           "gradientTransform", "rotate(90)", "abc"),
      edit("stop-color", "<linearGradient id='g'><stop stop-color='red'/><stop id='p' offset='1'",
           "/></linearGradient><rect width='16' height='16' fill='url(#g)'/>", "stop-color", "blue",
           "abc"),
      filter("blur-std-deviation", "feGaussianBlur id='p'", "stdDeviation", "2", "abc"),
      filter("color-matrix-type", "feColorMatrix id='p'", "type", "luminanceToAlpha", "abc"),
      filter("color-matrix-values", "feColorMatrix id='p' type='saturate'", "values", "0", "abc"),
  };
}

std::string CaseName(const testing::TestParamInfo<std::tuple<EditCase, Source>>& info) {
  std::ostringstream name;
  name << std::get<0>(info.param).name << "_" << std::get<1>(info.param);
  std::string result = name.str();
  for (char& c : result) {
    if (c == '-') {
      c = '_';
    }
  }
  return result;
}

INSTANTIATE_TEST_SUITE_P(Edits, TypedAttributeEditTest,
                         testing::Combine(testing::ValuesIn(EditCases()),
                                          testing::Values(Source::Store, Source::NoStore)),
                         CaseName);

INSTANTIATE_TEST_SUITE_P(InvalidValues, TypedAttributeEditTest,
                         testing::Combine(testing::ValuesIn(InvalidValueCases()),
                                          testing::Values(Source::Store, Source::NoStore)),
                         CaseName);

class InvalidValuesSourceEditTest : public testing::TestWithParam<EditCase> {};

// The same edits made in the source text, after a first frame.
TEST_P(InvalidValuesSourceEditTest, EditMatchesAFreshParse) {
  const EditCase& item = GetParam();
  if (item.needsFeature && !ActiveRendererSupportsFeature(item.feature)) {
    GTEST_SKIP() << "Feature disabled in this configuration";
  }
  std::optional<SVGDocument> document = Parse(item.body, Source::Store);
  std::optional<SVGDocument> fresh = Parse(item.expected, Source::Store);
  ASSERT_THAT(document, Optional(testing::_));
  ASSERT_THAT(fresh, Optional(testing::_));
  (void)RenderDocumentWithActiveBackend(*document);

  // Replace the whole value of the edited attribute, which follows the marker id.
  const std::string source(document->source());
  const std::string attribute = std::string(" ") + item.attribute + "='";
  const std::size_t start = source.find(attribute, source.find("id='p'")) + attribute.size();
  const std::size_t end = source.find('\'', start);
  ASSERT_THAT(end, Ne(std::string::npos));
  EXPECT_TRUE(document
                  ->applySourceEdit(xml::XMLEditIntent{
                      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(end)},
                      .replacement = item.value,
                      .sourceVersion = document->sourceVersion(),
                  })
                  .applied);
  ASSERT_THAT(document->source(), Eq(Document(item.expected)));
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(*document), RenderDocumentWithActiveBackend(*fresh),
      std::string(item.name) + "-source-edit", editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(InvalidValues, InvalidValuesSourceEditTest,
                         testing::ValuesIn(InvalidValueCases()),
                         [](const testing::TestParamInfo<EditCase>& info) {
                           std::string name = info.param.name;
                           std::ranges::replace(name, '-', '_');
                           return name;
                         });

/// Renders a freshly parsed document that has the content \p body. A document that does not parse
/// gives an empty bitmap, which matches no rendering.
RendererBitmap RenderFresh(std::string_view body, Source source) {
  std::optional<SVGDocument> document = Parse(body, source);
  EXPECT_THAT(document, Optional(testing::_));
  return document ? RenderDocumentWithActiveBackend(*document) : RendererBitmap{};
}

class TypedAttributeEditScopeTest : public testing::TestWithParam<Source> {};

// An edit to a value that does not parse reports the error, keeps the attribute text and leaves
// `style` alone. A valid value set afterwards applies.
TEST_P(TypedAttributeEditScopeTest, InvalidValueIsReportedAndCanBeReplaced) {
  const auto body = [](std::string_view width, std::string_view fill) {
    return "<rect id='p' height='8' width='" + std::string(width) +
           "'/><rect id='q' y='8' width='16' height='2' style='fill: lime' fill='" +
           std::string(fill) + "'/>";
  };
  std::optional<SVGDocument> document = Parse(body("8", "red"), GetParam());
  ASSERT_THAT(document, Optional(testing::_));
  SVGElement rect = document->querySelector("#p").value();
  SVGElement styled = document->querySelector("#q").value();
  (void)RenderDocumentWithActiveBackend(*document);

  EXPECT_THAT(document->setElementAttribute(rect, "width", "abc").diagnostic, Optional(testing::_));
  EXPECT_THAT(rect.getAttribute("width"), Optional(Eq("abc")));
  EXPECT_THAT(document->setElementAttribute(styled, "fill", "abc def").diagnostic,
              Optional(testing::_));

  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(*document),
                                       RenderFresh(body("abc", "abc def"), GetParam()),
                                       "invalid-value", editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(document->setElementAttribute(rect, "width", "12").diagnostic, Eq(std::nullopt));
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(*document), RenderFresh(body("12", "abc def"), GetParam()),
      "valid-value-after-invalid", editor::tests::PixelmatchIdentityParams());
}

// An invalid value set while an animation overrides the attribute does not show until the animation
// ends. The initial value then applies.
TEST_P(TypedAttributeEditScopeTest, InvalidValueDuringAnimationAppliesAfterIt) {
  const std::string rect = "<rect id='p' height='8' fill='blue'";
  std::optional<SVGDocument> document =
      Parse(rect + " width='4'><set attributeName='width' to='12' dur='2s'/></rect>", GetParam());
  ASSERT_THAT(document, Optional(testing::_));
  document->setTime(1);
  editor::tests::CompareBitmapToBitmap(RenderDocumentWithActiveBackend(*document),
                                       RenderFresh(rect + " width='12'/>", GetParam()), "animated",
                                       editor::tests::PixelmatchIdentityParams());

  SVGElement target = document->querySelector("#p").value();
  EXPECT_THAT(document->setElementAttribute(target, "width", "abc").diagnostic,
              Optional(testing::_));
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(*document), RenderFresh(rect + " width='12'/>", GetParam()),
      "invalid-value-while-animated", editor::tests::PixelmatchIdentityParams());
  document->setTime(3);
  editor::tests::CompareBitmapToBitmap(
      RenderDocumentWithActiveBackend(*document), RenderFresh(rect + " width='abc'/>", GetParam()),
      "invalid-value-after-animation", editor::tests::PixelmatchIdentityParams());
}

// An edit re-derives only the edited attribute: values set through the typed setters, most of
// which do not write attributes, survive, and the element keeps its identity with no subtree or
// document reparse.
TEST_P(TypedAttributeEditScopeTest, OnlyTheEditedAttributeIsReparsed) {
  const Source source = GetParam();
  std::optional<SVGDocument> parsed =
      Parse(MarkerOf("markerWidth='4' markerHeight='4' refY='1'"), source);
  ASSERT_THAT(parsed, Optional(testing::_));
  SVGDocument& document = *parsed;
  SVGMarkerElement marker = document.querySelector("#p")->cast<SVGMarkerElement>();
  marker.setRefY(Lengthd(3.0, Lengthd::Unit::None));
  marker.setMarkerHeight(Lengthd(2.0, Lengthd::Unit::None));
  const Entity entity = marker.unsafeEntityHandle().entity();

  const xml::ApplySourceEditResult set = document.setElementAttribute(marker, "refX", "2");
  EXPECT_THAT(set.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(marker.refX(), Eq(Lengthd(2.0, Lengthd::Unit::None)));
  EXPECT_THAT(marker.refY(), Eq(Lengthd(3.0, Lengthd::Unit::None)));
  EXPECT_THAT(marker.markerHeight(), Eq(Lengthd(2.0, Lengthd::Unit::None)));

  const xml::ApplySourceEditResult removed = document.removeElementAttribute(marker, "markerWidth");
  EXPECT_THAT(marker.markerWidth(), Eq(Lengthd(3.0, Lengthd::Unit::None)));
  EXPECT_THAT(marker.refY(), Eq(Lengthd(3.0, Lengthd::Unit::None)));
  EXPECT_THAT(document.querySelector("#p")->unsafeEntityHandle().entity(), Eq(entity));

  if (source == Source::Store) {
    for (const xml::ApplySourceEditResult* result : {&set, &removed}) {
      EXPECT_THAT(result->applied, testing::IsTrue()) << "the source edit must apply";
      EXPECT_THAT(result->scope, Ne(xml::ReparseScope::Document));
      EXPECT_THAT(result->scope, Ne(xml::ReparseScope::ElementSubtree));
      EXPECT_THAT(result->mutations,
                  ElementsAre(Field(&xml::XMLMutation::kind,
                                    testing::AnyOf(xml::XMLMutation::Kind::AttributeSet,
                                                   xml::XMLMutation::Kind::AttributeRemoved))));
    }
  }
}

// `href` takes precedence over `xlink:href`: setting `xlink:href` beside `href` keeps the `href`
// link, and removing `href` falls back to `xlink:href`.
TEST_P(TypedAttributeEditScopeTest, HrefTakesPrecedenceOverXlinkHref) {
  std::optional<SVGDocument> document = Parse(LinearOf(Href("#q")), GetParam());
  ASSERT_THAT(document, Optional(testing::_));
  SVGLinearGradientElement gradient =
      document->querySelector("#p")->cast<SVGLinearGradientElement>();
  gradient.setAttribute(AttributeName("xlink:href"), "#other");
  EXPECT_THAT(gradient.href(), Optional(RcString("#q")));
  gradient.removeAttribute(AttributeName("href"));
  EXPECT_THAT(gradient.href(), Optional(RcString("#other")));
  gradient.removeAttribute(AttributeName("xlink:href"));
  EXPECT_THAT(gradient.href(), Eq(std::nullopt));
}

// Loading and runtime edits both follow the SVG 2 rule that `href` takes precedence over
// `xlink:href` on a gradient that carries both links.
TEST_P(TypedAttributeEditScopeTest, LoadAndRuntimeHrefPrecedenceMatchSpec) {
  std::optional<SVGDocument> document = Parse(TemplateOf("href='#q' xlink:href='#r'"), GetParam());
  ASSERT_THAT(document, Optional(testing::_));
  SVGLinearGradientElement gradient =
      document->querySelector("#p")->cast<SVGLinearGradientElement>();
  EXPECT_THAT(gradient.href(), Optional(RcString("#q")));

  gradient.setAttribute(AttributeName("xlink:href"), "#other");
  EXPECT_THAT(gradient.href(), Optional(RcString("#q")));
}

// `spacing` changes no pixels in this renderer, so its edits are checked on the typed state the
// text layout reads.
TEST_P(TypedAttributeEditScopeTest, TextPathSpacingEditUpdatesTheTypedState) {
  std::optional<SVGDocument> document =
      Parse(TextOf("<text font-size='6'><textPath id='p' href='#a'>Text on</textPath></text>"),
            GetParam());
  ASSERT_THAT(document, Optional(testing::_));
  SVGElement textPath = *document->querySelector("#p");
  const auto spacing = [&]() {
    return textPath.unsafeEntityHandle().get<components::TextPathComponent>().spacing;
  };
  ASSERT_THAT(spacing(), Eq(components::TextPathSpacing::Exact));
  textPath.setAttribute(AttributeName("spacing"), "auto");
  EXPECT_THAT(spacing(), Eq(components::TextPathSpacing::Auto));
  textPath.setAttribute(AttributeName("spacing"), "sideways");
  EXPECT_THAT(spacing(), Eq(components::TextPathSpacing::Exact));
  textPath.setAttribute(AttributeName("spacing"), "auto");
  textPath.removeAttribute(AttributeName("spacing"));
  EXPECT_THAT(spacing(), Eq(components::TextPathSpacing::Exact));
}

// The typed setters re-lay out text that a retained renderer has already drawn.
TEST_P(TypedAttributeEditScopeTest, TextPathTypedSettersRenderLikeAFreshParse) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    GTEST_SKIP() << "Feature disabled in this configuration";
  }
  const auto textPathWith = [](std::string_view attributes) {
    return TextOf("<text font-size='6'><textPath id='p' href='#a' " + std::string(attributes) +
                  ">Text on</textPath></text>");
  };
  const std::pair<const char*, std::function<void(SVGTextPathElement&)>> edits[] = {
      {"method='stretch'",
       [](SVGTextPathElement& textPath) { textPath.setMethod(TextPathMethod::Stretch); }},
      {"side='right'", [](SVGTextPathElement& textPath) { textPath.setSide(TextPathSide::Right); }},
  };
  for (const auto& [attribute, edit] : edits) {
    SCOPED_TRACE(attribute);
    std::optional<SVGDocument> fresh = Parse(textPathWith(attribute), GetParam());
    std::optional<SVGDocument> document = Parse(textPathWith(""), GetParam());
    ASSERT_THAT(fresh, Optional(testing::_));
    ASSERT_THAT(document, Optional(testing::_));
    const RendererBitmap expected = RenderDocumentWithActiveBackend(*fresh);

    std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
    renderer->draw(*document);
    const std::string label = "text-path-typed-" + std::string(attribute, 4);
    ASSERT_THAT(IdentityMismatchCount(SnapshotActiveFrame(*renderer), expected, label + "-premise"),
                Gt(0));

    SVGTextPathElement textPath = document->querySelector("#p")->cast<SVGTextPathElement>();
    edit(textPath);
    renderer->draw(*document);
    editor::tests::CompareBitmapToBitmap(SnapshotActiveFrame(*renderer), expected, label,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// The typed setters write the attribute and update the source text when stored, and later edits
// to an authored attribute still apply.
TEST_P(TypedAttributeEditScopeTest, TextPathTypedSettersKeepAuthoredAttributesEditable) {
  std::optional<SVGDocument> document =
      Parse(TextOf("<text font-size='6'><textPath id='p' href='#a' method='align' "
                   "spacing='exact' side='left'>Text on</textPath></text>"),
            GetParam());
  ASSERT_THAT(document, Optional(testing::_));
  SVGTextPathElement textPath = document->querySelector("#p")->cast<SVGTextPathElement>();
  // The getters read the attributes and text layout reads the component, so both are checked.
  const auto expectKeywords = [&](std::string_view step, TextPathMethod method,
                                  TextPathSpacing spacing, TextPathSide side) {
    SCOPED_TRACE(step);
    EXPECT_THAT(textPath.method(), Eq(method));
    EXPECT_THAT(textPath.spacing(), Eq(spacing));
    EXPECT_THAT(textPath.side(), Eq(side));
    const auto& component = textPath.unsafeEntityHandle().get<components::TextPathComponent>();
    EXPECT_THAT(component.method, Eq(method));
    EXPECT_THAT(component.spacing, Eq(spacing));
    EXPECT_THAT(component.side, Eq(side));
  };
  const auto setAll = [&]() {
    textPath.setMethod(TextPathMethod::Stretch);
    textPath.setSpacing(TextPathSpacing::Auto);
    textPath.setSide(TextPathSide::Right);
  };

  setAll();
  expectKeywords("after the typed setters", TextPathMethod::Stretch, TextPathSpacing::Auto,
                 TextPathSide::Right);
  if (GetParam() == Source::Store) {
    EXPECT_THAT(document->source(), testing::AllOf(testing::HasSubstr("method='stretch'"),
                                                   testing::HasSubstr("spacing='auto'"),
                                                   testing::HasSubstr("side='right'")));
  } else {
    EXPECT_EQ(document->source(), "");
  }

  textPath.setAttribute("method", "align");
  textPath.setAttribute("spacing", "exact");
  textPath.setAttribute("side", "left");
  expectKeywords("after setAttribute", TextPathMethod::Align, TextPathSpacing::Exact,
                 TextPathSide::Left);

  setAll();
  textPath.removeAttribute("method");
  textPath.removeAttribute("spacing");
  textPath.removeAttribute("side");
  expectKeywords("after removeAttribute", TextPathMethod::Align, TextPathSpacing::Exact,
                 TextPathSide::Left);
  EXPECT_THAT(textPath.getAttribute("method"), Eq(std::nullopt));
  EXPECT_THAT(textPath.getAttribute("spacing"), Eq(std::nullopt));
  EXPECT_THAT(textPath.getAttribute("side"), Eq(std::nullopt));
}

TEST(TypedAttributeEditProgrammaticTest, ProgrammaticDocumentAppliesTypedAttributeEdits) {
  auto renderDoc = [](SVGDocument& doc) {
    doc.setCanvasSize(kCanvasSize, kCanvasSize);
    std::unique_ptr<RendererInterface> renderer = CreateRendererInstance(ActiveRendererBackend());
    renderer->draw(doc);
    return renderer->takeSnapshot();
  };

  // Polyline `points` set and removed on a document built without SVGParser.
  {
    SVGDocument document;
    document.svgElement().setAttribute(AttributeName("width"), "16");
    document.svgElement().setAttribute(AttributeName("height"), "16");
    SVGPolylineElement polyline = SVGPolylineElement::Create(document);
    polyline.setAttribute(AttributeName("fill"), "none");
    polyline.setAttribute(AttributeName("stroke"), "red");
    polyline.setAttribute(AttributeName("stroke-width"), "2");
    document.svgElement().appendChild(polyline);

    EXPECT_THAT(document.setElementAttribute(polyline, AttributeName("points"), "2,2 14,2 14,14")
                    .diagnostic,
                Eq(std::nullopt));
    auto expectedSet =
        Parse("<polyline fill='none' stroke='red' stroke-width='2' points='2,2 14,2 14,14'/>",
              Source::NoStore);
    ASSERT_THAT(expectedSet, Optional(testing::_));
    editor::tests::CompareBitmapToBitmap(renderDoc(document), renderDoc(*expectedSet),
                                         "programmatic_polyline_set",
                                         editor::tests::PixelmatchIdentityParams());

    EXPECT_THAT(document.removeElementAttribute(polyline, AttributeName("points")).diagnostic,
                Eq(std::nullopt));
    auto expectedRemoved =
        Parse("<polyline fill='none' stroke='red' stroke-width='2'/>", Source::NoStore);
    ASSERT_THAT(expectedRemoved, Optional(testing::_));
    editor::tests::CompareBitmapToBitmap(renderDoc(document), renderDoc(*expectedRemoved),
                                         "programmatic_polyline_remove",
                                         editor::tests::PixelmatchIdentityParams());
  }

  // Marker `refX` / `markerWidth` / `markerHeight` set on a document built without SVGParser.
  {
    SVGDocument document;
    document.svgElement().setAttribute(AttributeName("width"), "16");
    document.svgElement().setAttribute(AttributeName("height"), "16");
    SVGDefsElement defs = SVGDefsElement::Create(document);
    SVGMarkerElement marker = SVGMarkerElement::Create(document);
    marker.setId("m");
    marker.setAttribute(AttributeName("markerUnits"), "userSpaceOnUse");
    marker.setAttribute(AttributeName("markerWidth"), "6");
    marker.setAttribute(AttributeName("markerHeight"), "6");
    marker.setAttribute(AttributeName("refX"), "3");
    marker.setAttribute(AttributeName("refY"), "3");
    SVGRectElement dot = SVGRectElement::Create(document);
    dot.setAttribute(AttributeName("width"), "6");
    dot.setAttribute(AttributeName("height"), "6");
    dot.setAttribute(AttributeName("fill"), "blue");
    marker.appendChild(dot);
    defs.appendChild(marker);
    document.svgElement().appendChild(defs);

    SVGPathElement path = SVGPathElement::Create(document);
    path.setAttribute(AttributeName("d"), "M 4 8 L 12 8");
    path.setAttribute(AttributeName("stroke"), "black");
    path.setAttribute(AttributeName("marker-start"), "url(#m)");
    document.svgElement().appendChild(path);

    auto expected = Parse(
        "<defs><marker id='m' markerUnits='userSpaceOnUse' markerWidth='6' markerHeight='6' "
        "refX='3' refY='3'><rect width='6' height='6' fill='blue'/></marker></defs>"
        "<path d='M 4 8 L 12 8' stroke='black' marker-start='url(#m)'/>",
        Source::NoStore);
    ASSERT_THAT(expected, Optional(testing::_));
    editor::tests::CompareBitmapToBitmap(renderDoc(document), renderDoc(*expected),
                                         "programmatic_marker_set",
                                         editor::tests::PixelmatchIdentityParams());
  }

  // Geometry `pathLength` and `<symbol>` `width` set on a document built without SVGParser.
  {
    SVGDocument document;
    document.svgElement().setAttribute(AttributeName("width"), "16");
    document.svgElement().setAttribute(AttributeName("height"), "16");

    SVGPathElement path = SVGPathElement::Create(document);
    path.setAttribute(AttributeName("d"), "M 2 8 H 14");
    path.setAttribute(AttributeName("stroke"), "black");
    path.setAttribute(AttributeName("stroke-width"), "3");
    path.setAttribute(AttributeName("stroke-dasharray"), "2 2");
    path.setAttribute(AttributeName("fill"), "none");
    EXPECT_THAT(document.setElementAttribute(path, AttributeName("pathLength"), "4").diagnostic,
                Eq(std::nullopt));
    document.svgElement().appendChild(path);

    auto expected = Parse(
        "<path d='M 2 8 H 14' stroke='black' stroke-width='3' stroke-dasharray='2 2' "
        "fill='none' pathLength='4'/>",
        Source::NoStore);
    ASSERT_THAT(expected, Optional(testing::_));
    editor::tests::CompareBitmapToBitmap(renderDoc(document), renderDoc(*expected),
                                         "programmatic_path_length_set",
                                         editor::tests::PixelmatchIdentityParams());
  }

  {
    SVGDocument document;
    document.svgElement().setAttribute(AttributeName("width"), "16");
    document.svgElement().setAttribute(AttributeName("height"), "16");

    SVGDefsElement defs = SVGDefsElement::Create(document);
    SVGSymbolElement symbol = SVGSymbolElement::Create(document);
    symbol.setId("sym");
    symbol.setAttribute(AttributeName("viewBox"), "0 0 10 10");
    EXPECT_THAT(document.setElementAttribute(symbol, AttributeName("width"), "8").diagnostic,
                Eq(std::nullopt));
    EXPECT_THAT(document.setElementAttribute(symbol, AttributeName("height"), "8").diagnostic,
                Eq(std::nullopt));
    SVGRectElement box = SVGRectElement::Create(document);
    box.setAttribute(AttributeName("width"), "10");
    box.setAttribute(AttributeName("height"), "10");
    box.setAttribute(AttributeName("fill"), "green");
    symbol.appendChild(box);
    defs.appendChild(symbol);
    document.svgElement().appendChild(defs);

    SVGUseElement use = SVGUseElement::Create(document);
    use.setAttribute(AttributeName("href"), "#sym");
    document.svgElement().appendChild(use);

    auto expected = Parse(
        "<defs><symbol id='sym' viewBox='0 0 10 10' width='8' height='8'>"
        "<rect width='10' height='10' fill='green'/></symbol></defs>"
        "<use href='#sym'/>",
        Source::NoStore);
    ASSERT_THAT(expected, Optional(testing::_));
    editor::tests::CompareBitmapToBitmap(renderDoc(document), renderDoc(*expected),
                                         "programmatic_symbol_size_set",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_P(TypedAttributeEditScopeTest, RemoveUseGeometryAttributeAllowsStylesheetRule) {
  struct AttrCase {
    const char* name;
    const char* remainingAttrs;
  };
  const std::array<AttrCase, 4> cases = {{
      {"x", "y='1' width='4' height='4'"},
      {"y", "x='1' width='4' height='4'"},
      {"width", "x='1' y='1' height='4'"},
      {"height", "x='1' y='1' width='4'"},
  }};

  const auto makeBody = [](std::string_view useAttrs) {
    return "<style>use { x: 5px; y: 6px; width: 10px; height: 8px; }</style>"
           "<defs><symbol id='sym' viewBox='0 0 10 10'>"
           "<rect width='10' height='10' fill='green'/></symbol></defs>"
           "<use id='p' href='#sym' " +
           std::string(useAttrs) + "/>";
  };

  for (const AttrCase& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    auto edited = Parse(makeBody("x='1' y='1' width='4' height='4'"), GetParam());
    auto fresh = Parse(makeBody(testCase.remainingAttrs), GetParam());
    ASSERT_THAT(edited, Optional(testing::_));
    ASSERT_THAT(fresh, Optional(testing::_));

    std::unique_ptr<RendererInterface> warm = CreateActiveRendererInstance();
    warm->draw(*edited);
    auto useElement = edited->querySelector("#p");
    ASSERT_THAT(useElement, Optional(testing::_));
    useElement->removeAttribute(AttributeName(testCase.name));
    warm->draw(*edited);

    const RendererBitmap expected = RenderDocumentWithActiveBackend(*fresh);

    std::string label = "remove_use_";
    label += testCase.name;
    label += "_allows_stylesheet";
    editor::tests::CompareBitmapToBitmap(warm->takeSnapshot(), expected, label,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

INSTANTIATE_TEST_SUITE_P(Sources, TypedAttributeEditScopeTest,
                         testing::Values(Source::Store, Source::NoStore),
                         [](const testing::TestParamInfo<Source>& info) {
                           std::ostringstream name;
                           name << info.param;
                           return name.str();
                         });

}  // namespace
}  // namespace donner::svg
