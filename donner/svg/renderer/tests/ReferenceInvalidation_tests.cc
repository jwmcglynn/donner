/// @file
/// An edit of an element that another element draws through a reference puts the referencing
/// element in the dirty set, so a renderer that redraws by dirty element redraws it too, without
/// turning an edit the retained render-tree update applies into a whole-document rebuild.
#include "donner/svg/components/ReferenceInvalidation.h"

#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ostream>
#include <random>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/Transform.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/components/AttachedIdLookup.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

namespace donner::svg::components {
namespace {

using testing::Eq;
using testing::Optional;

constexpr Vector2i kCanvasSize(96, 96);

/// Matches dirty flags that include every flag in \p expected.
MATCHER_P(HasDirtyFlags, expected, "has dirty flags " + testing::PrintToString(expected)) {
  return (arg & expected) == expected;
}

/// Parses \p body at a 96x96 canvas and draws it once, so the render tree is built.
SVGDocument DrawnDocument(std::string_view body) {
  SVGDocument document = instantiateSubtree(body, {}, kCanvasSize);
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  renderer->draw(document);
  return document;
}

Entity EntityOf(SVGDocument& document, const char* selector) {
  std::optional<SVGElement> element = document.querySelector(selector);
  EXPECT_TRUE(element.has_value()) << selector;
  return element.has_value() ? element->unsafeEntityHandle().entity() : entt::null;
}

/// The dirty flags of \p selector, or `std::nullopt` when it is clean.
std::optional<uint16_t> DirtyFlagsOf(SVGDocument& document, const char* selector) {
  const auto* dirty =
      document.unsafeRegistry().try_get<DirtyFlagsComponent>(EntityOf(document, selector));
  return dirty != nullptr ? std::optional<uint16_t>(dirty->flags) : std::nullopt;
}

void Translate(SVGDocument& document, const char* selector, Vector2d offset) {
  document.querySelector(selector)->cast<SVGGraphicsElement>().setTransform(
      Transform2d::Translate(offset));
}

/// Appends the elements below \p parent that have \p id to \p result, in document order, by
/// visiting all of them.
void CollectElementsWithId(const SVGElement& parent, std::string_view id,
                           std::vector<Entity>& result) {
  for (std::optional<SVGElement> child = parent.firstChild(); child; child = child->nextSibling()) {
    if (child->id() == id) {
      result.push_back(child->unsafeEntityHandle().entity());
    }
    CollectElementsWithId(*child, id, result);
  }
}

/// Expects the lookups of \p id to agree with a visit of the whole document. No element has the
/// empty id.
void ExpectLookupsMatchTheDocument(SVGDocument& document, const char* id) {
  std::vector<Entity> matches;
  if (*id != '\0') {
    CollectElementsWithId(document.svgElement(), id, matches);
  }
  Registry& registry = document.unsafeRegistry();
  if (matches.empty()) {
    EXPECT_THAT(FindAttachedEntityById(registry, id), Eq(Entity(entt::null))) << id;
    EXPECT_THAT(FindFirstAttachedEntityById(registry, id), Eq(Entity(entt::null))) << id;
  } else {
    EXPECT_THAT(matches, testing::Contains(FindAttachedEntityById(registry, id))) << id;
    EXPECT_THAT(FindFirstAttachedEntityById(registry, id), Eq(matches.front())) << id;
  }
}

/// Makes random edits of the ids, the tree and the source of a document, in which several elements
/// may have the same id, be outside the document, or be drawn as copies.
class RandomIdEdits {
public:
  RandomIdEdits() {
    for (int i = 0; i < 4; ++i) {
      groups_.push_back(SVGGElement::Create(document_));
      document_.svgElement().appendChild(groups_.back());
    }
  }

  SVGDocument& document() { return document_; }

  void editOnce() {
    if (pick(3) == 0) {
      editSource();
    } else {
      editTree();
    }
  }

private:
  void editTree() {
    const std::size_t kind = pick(8);
    if (rects_.size() < 6 || kind == 0) {
      rects_.push_back(SVGRectElement::Create(document_));
      setRandomId(rects_.back());
      return;
    }
    SVGElement& group = groups_[pick(groups_.size())];
    const std::size_t index = pick(rects_.size());
    switch (kind) {
      case 1: setRandomId(rects_[index]); break;
      case 2: rects_[index].removeAttribute("id"); break;
      case 3: group.appendChild(rects_[index]); break;
      case 4: rects_[index].remove(); break;
      case 5: document_.svgElement().appendChild(group); break;
      case 6: group.remove(); break;
      default:
        // Without a reference to it, an element outside the document is deleted.
        rects_.erase(rects_.begin() + static_cast<std::ptrdiff_t>(index));
        break;
    }
  }

  /// Changes an id in the source text, deletes an element from it, or takes the last such edit
  /// back.
  void editSource() {
    const std::string source(document_.source());
    const std::size_t kind = pick(3);
    if (kind == 0) {
      if (undo_ && undo_->sourceVersion == document_.sourceVersion()) {
        replaceSource(undo_->start, undo_->length, undo_->text);
      }
      return;
    }
    const std::string_view needle = kind == 1 ? " id=\"" : "<rect";
    std::vector<std::size_t> starts;
    for (std::size_t at = source.find(needle); at != std::string::npos;
         at = source.find(needle, at + 1)) {
      starts.push_back(at);
    }
    if (starts.empty()) {
      return;
    }
    const std::size_t start = starts[pick(starts.size())];
    if (kind == 1) {
      const std::size_t value = start + needle.size();
      replaceSource(value, source.find('"', value) - value, randomId());
    } else if (const std::size_t end = source.find("/>", start);
               end != std::string::npos && end < source.find('<', start + 1)) {
      replaceSource(start, end + 2 - start, "");
    }
  }

  /// Replaces \p length bytes of the source from \p start with \p text, and records the way back.
  void replaceSource(std::size_t start, std::size_t length, const std::string& text) {
    const std::string before(document_.source().substr(start, length));
    const xml::ApplySourceEditResult result = document_.applySourceEdit(xml::XMLEditIntent{
        SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + length)}, text,
        document_.sourceVersion()});
    EXPECT_TRUE(result.applied) << "\"" << before << "\" to \"" << text << "\"";
    undo_ = SourceEdit{start, text.size(), before, document_.sourceVersion()};
  }

  std::size_t pick(std::size_t count) { return random_() % count; }

  /// Returns one of three ids, or an empty one.
  std::string randomId() {
    const std::size_t index = pick(4);
    return index < 3 ? std::string(1, "abc"[index]) : std::string();
  }

  void setRandomId(SVGElement& element) {
    const std::string id = randomId();
    if (pick(2) == 0) {
      element.setId(id);
    } else {
      element.setAttribute("id", id);
    }
  }

  std::mt19937 random_{3314};
  SVGDocument document_ = instantiateSubtree(
      R"svg(<use href="#a"/><use href="#b"/><rect id="c" width="8" height="8"/>)svg", {},
      kCanvasSize);
  std::vector<SVGElement> groups_;
  std::vector<SVGElement> rects_;

  /// An edit of the source that restores what it was before the last one.
  struct SourceEdit {
    std::size_t start;
    std::size_t length;
    std::string text;
    std::uint64_t sourceVersion;  ///< The version of the source that the edit applies to.
  };
  std::optional<SourceEdit> undo_;
};

TEST(ReferenceInvalidationDeathTest, IdsDoNotChangeInPlace) {
  SVGDocument document = instantiateSubtree(R"(<rect id="a"/>)", {}, kCanvasSize);
  const Entity entity = EntityOf(document, "#a");
  EXPECT_DEATH_IF_SUPPORTED(
      document.unsafeRegistry().emplace_or_replace<IdComponent>(entity, RcString("b")),
      "emplace a new one to change an ID");
}

TEST(ReferenceInvalidationTest, IdLookupsMatchTheDocumentAfterRandomEdits) {
  RandomIdEdits edits;
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  for (int step = 0; step < 1500 && !testing::Test::HasFailure(); ++step) {
    SCOPED_TRACE(testing::Message() << "step " << step);
    edits.editOnce();
    if (step % 50 == 0) {
      renderer->draw(edits.document());  // Copies the targets of the `<use>` elements.
    }
    for (const char* id : {"a", "b", "c", "missing", ""}) {
      ExpectLookupsMatchTheDocument(edits.document(), id);
    }
  }
}

constexpr std::string_view kTwoTextPaths = R"svg(
  <g id="group">
    <path id="first" d="M 10 30 L 90 30"/>
  </g>
  <path id="second" d="M 10 70 L 90 70"/>
  <text id="followsFirst" font-size="12"><textPath href="#first">One</textPath></text>
  <text id="followsSecond" font-size="12"><textPath href="#second">Two</textPath></text>)svg";

TEST(ReferenceInvalidationTest, PathEditRelaysOutTextAlongIt) {
  SVGDocument document = DrawnDocument(kTwoTextPaths);

  document.querySelector("#first")->setAttribute("d", "M 10 40 L 90 20");
  InvalidateReferenceDependents(document.unsafeRegistry());

  EXPECT_THAT(DirtyFlagsOf(document, "#followsFirst"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::TextGeometry |
                                     DirtyFlagsComponent::RenderInstance)));
  EXPECT_THAT(DirtyFlagsOf(document, "#followsSecond"), Eq(std::nullopt));
}

TEST(ReferenceInvalidationTest, PathTransformRelaysOutTextAlongIt) {
  SVGDocument document = DrawnDocument(kTwoTextPaths);

  Translate(document, "#second", Vector2d(0, -12));
  InvalidateReferenceDependents(document.unsafeRegistry());

  EXPECT_THAT(DirtyFlagsOf(document, "#followsSecond"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::TextGeometry)));
  EXPECT_THAT(DirtyFlagsOf(document, "#followsFirst"), Eq(std::nullopt));
}

TEST(ReferenceInvalidationTest, PathRestyleRelaysOutTextAlongIt) {
  SVGDocument document = DrawnDocument(kTwoTextPaths);

  document.querySelector("#second")->setStyle("stroke: blue");
  InvalidateReferenceDependents(document.unsafeRegistry());

  EXPECT_THAT(DirtyFlagsOf(document, "#followsSecond"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::TextGeometry)));
}

// Text along a path ignores the transforms of the path's ancestors, and compositing changes cannot
// move the path, so these edits keep the text's layout.
TEST(ReferenceInvalidationTest, EditsThatCannotMoveThePathKeepTheLayout) {
  for (const auto& [label, edit] :
       std::initializer_list<std::pair<const char*, void (*)(SVGDocument&)>>{
           {"ancestor transform", [](SVGDocument& d) { Translate(d, "#group", Vector2d(0, 20)); }},
           {"ancestor opacity",
            [](SVGDocument& d) { d.querySelector("#group")->setAttribute("opacity", "0.5"); }},
           {"path opacity",
            [](SVGDocument& d) { d.querySelector("#first")->setAttribute("opacity", "0.5"); }},
       }) {
    SCOPED_TRACE(label);
    SVGDocument document = DrawnDocument(kTwoTextPaths);
    edit(document);
    InvalidateReferenceDependents(document.unsafeRegistry());
    EXPECT_THAT(DirtyFlagsOf(document, "#followsFirst"), Eq(std::nullopt));
  }
}

// A restyle of the path's ancestor can move the path: here it changes the font size that the
// path's `em` geometry resolves against.
TEST(ReferenceInvalidationTest, AncestorRestyleRelaysOutTextAlongThePath) {
  SVGDocument document = DrawnDocument(R"svg(
    <g id="sized" font-size="10"><rect id="box" x="1em" y="2em" width="5em" height="2em"/></g>
    <text id="followsBox" font-size="12"><textPath href="#box">Around</textPath></text>)svg");

  document.querySelector("#sized")->setAttribute("font-size", "14");
  InvalidateReferenceDependents(document.unsafeRegistry());

  EXPECT_THAT(DirtyFlagsOf(document, "#followsBox"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::TextGeometry)));
}

constexpr std::string_view kFeImageHosts = R"svg(
  <defs>
    <filter id="ofA" filterUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
      <feImage href="#a"/>
    </filter>
    <filter id="ofGroup" filterUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
      <feImage href="#group"/>
    </filter>
    <filter id="aliasOfA" href="#ofA"/>
  </defs>
  <rect id="a" x="4" y="4" width="10" height="10" fill="red"/>
  <g id="group"><rect id="b" x="20" y="4" width="10" height="10" fill="blue"/></g>
  <rect id="hostOfA" y="40" width="30" height="20" filter="url(#ofA)"/>
  <rect id="hostOfAlias" x="32" y="40" width="30" height="20" filter="url(#aliasOfA)"/>
  <rect id="hostOfGroup" x="64" y="40" width="30" height="20" filter="url(#ofGroup)"/>
  <rect id="listHostOfA" y="62" width="30" height="20" filter="url(#ofA) saturate(1)"/>
  <rect id="secondStageOfA" x="32" y="62" width="30" height="20"
        filter="url(#ofGroup) url(#ofA)"/>)svg";

TEST(ReferenceInvalidationTest, FeImageTargetEditRedrawsEveryFilterThatDrawsIt) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filters are disabled in this configuration";
  }
  SVGDocument document = DrawnDocument(kFeImageHosts);

  document.querySelector("#a")->setAttribute("x", "8");
  InvalidateReferenceDependents(document.unsafeRegistry());

  for (const char* host : {"#hostOfA", "#hostOfAlias", "#listHostOfA", "#secondStageOfA"}) {
    EXPECT_THAT(DirtyFlagsOf(document, host),
                Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent |
                                       DirtyFlagsComponent::RenderInstance)))
        << host;
  }
  EXPECT_THAT(DirtyFlagsOf(document, "#hostOfGroup"), Eq(std::nullopt));
}

TEST(ReferenceInvalidationTest, FeImageTargetDescendantMoveRedrawsTheFilter) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filters are disabled in this configuration";
  }
  SVGDocument document = DrawnDocument(kFeImageHosts);

  Translate(document, "#b", Vector2d(6, 0));
  InvalidateReferenceDependents(document.unsafeRegistry());

  EXPECT_THAT(DirtyFlagsOf(document, "#hostOfGroup"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  EXPECT_THAT(DirtyFlagsOf(document, "#secondStageOfA"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  EXPECT_THAT(DirtyFlagsOf(document, "#hostOfA"), Eq(std::nullopt));
  EXPECT_THAT(DirtyFlagsOf(document, "#hostOfAlias"), Eq(std::nullopt));
}

// An feImage of a group that holds an element filtered with another feImage redraws when the inner
// feImage's target moves.
TEST(ReferenceInvalidationTest, NestedFeImageRedrawsTheOuterFilter) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filters are disabled in this configuration";
  }
  SVGDocument document = DrawnDocument(R"svg(
    <defs>
      <filter id="inner" filterUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <feImage href="#a"/>
      </filter>
      <filter id="outer" filterUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <feImage href="#wrap"/>
      </filter>
    </defs>
    <rect id="a" x="4" y="4" width="10" height="10" fill="red"/>
    <g id="wrap"><rect id="innerHost" y="40" width="30" height="20" filter="url(#inner)"/></g>
    <rect id="outerHost" x="40" y="40" width="30" height="20" filter="url(#outer)"/>)svg");

  Translate(document, "#a", Vector2d(6, 0));
  InvalidateReferenceDependents(document.unsafeRegistry());

  EXPECT_THAT(DirtyFlagsOf(document, "#innerHost"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  EXPECT_THAT(DirtyFlagsOf(document, "#outerHost"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
}

/// A chain of \p length filters, each taking its primitives from the previous one through `href`;
/// the first holds `<feImage href="#a">`, and when \p cycle is set it takes its primitives from the
/// last. `#host` uses the last filter.
std::string FilterHrefChain(int length, bool cycle) {
  std::string defs =
      "<defs><filter id='f0' filterUnits='userSpaceOnUse' x='0' y='0' width='96' "
      "height='96'" +
      std::string(cycle ? " href='#f" + std::to_string(length - 1) + "'" : "") +
      "><feImage href='#a'/></filter>";
  for (int i = 1; i < length; ++i) {
    defs += "<filter id='f" + std::to_string(i) + "' href='#f" + std::to_string(i - 1) + "'/>";
  }
  return defs + "</defs><rect id='a' width='10' height='10' fill='red'/>" +
         "<rect id='host' y='40' width='30' height='20' filter='url(#f" +
         std::to_string(length - 1) + ")'/>";
}

TEST(ReferenceInvalidationTest, LongAndCyclicFilterHrefChainsReachTheHost) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::FilterEffects)) {
    GTEST_SKIP() << "Filters are disabled in this configuration";
  }
  for (const bool cycle : {false, true}) {
    SCOPED_TRACE(cycle ? "cycle" : "chain");
    SVGDocument document = DrawnDocument(FilterHrefChain(2000, cycle));
    Translate(document, "#a", Vector2d(6, 0));
    InvalidateReferenceDependents(document.unsafeRegistry());
    EXPECT_THAT(DirtyFlagsOf(document, "#host"),
                Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  }
}

TEST(ReferenceInvalidationTest, CleanDocumentStaysClean) {
  SVGDocument document = DrawnDocument(kFeImageHosts);

  InvalidateReferenceDependents(document.unsafeRegistry());

  EXPECT_TRUE(document.unsafeRegistry().view<DirtyFlagsComponent>().empty());
}

constexpr std::string_view kClipAndMaskHosts = R"svg(
  <defs>
    <clipPath id="clip"><use href="#target"/></clipPath>
    <mask id="copy" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
      <use href="#target"/>
    </mask>
    <clipPath id="other"><rect width="10" height="10"/></clipPath>
    <clipPath id="own"><rect id="ownChild" width="40" height="40"/></clipPath>
  </defs>
  <g id="holder"><circle id="target" cx="20" cy="20" r="8" fill="white"/></g>
  <rect id="free" x="70" y="4" width="10" height="10"/>
  <rect id="clipped" y="40" width="30" height="20" clip-path="url(#clip)"/>
  <rect id="cssClipped" x="32" y="40" width="30" height="20" style="clip-path: url(#clip)"/>
  <rect id="masked" x="64" y="40" width="30" height="20" mask="url(#copy)"/>
  <rect id="cssMasked" y="62" width="30" height="20" style="mask: url(#copy)"/>
  <rect id="otherClipped" x="32" y="62" width="30" height="20" clip-path="url(#other)"/>
  <rect id="ownClipped" x="64" y="62" width="30" height="20" clip-path="url(#own)"/>)svg";

constexpr std::initializer_list<const char*> kHostsOfTarget = {"#clipped", "#cssClipped", "#masked",
                                                               "#cssMasked"};

TEST(ReferenceInvalidationTest, UseTargetEditRedrawsEveryElementClippedOrMaskedByACopy) {
  for (const auto& [label, edit] :
       std::initializer_list<std::pair<const char*, void (*)(SVGDocument&)>>{
           {"move", [](SVGDocument& d) { Translate(d, "#target", Vector2d(6, 0)); }},
           {"resize", [](SVGDocument& d) { d.querySelector("#target")->setAttribute("r", "12"); }},
       }) {
    SCOPED_TRACE(label);
    SVGDocument document = DrawnDocument(kClipAndMaskHosts);
    edit(document);
    InvalidateReferenceDependents(document.unsafeRegistry());

    for (const char* host : kHostsOfTarget) {
      EXPECT_THAT(DirtyFlagsOf(document, host),
                  Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent |
                                         DirtyFlagsComponent::RenderInstance)))
          << host;
    }
    EXPECT_THAT(DirtyFlagsOf(document, "#otherClipped"), Eq(std::nullopt));
    EXPECT_THAT(DirtyFlagsOf(document, "#ownClipped"), Eq(std::nullopt));
  }
}

// A clip path whose own child moves, with no `<use>`, redraws what it clips.
TEST(ReferenceInvalidationTest, ClipPathChildEditRedrawsTheClippedElement) {
  SVGDocument document = DrawnDocument(kClipAndMaskHosts);

  Translate(document, "#ownChild", Vector2d(6, 0));
  InvalidateReferenceDependents(document.unsafeRegistry());

  EXPECT_THAT(DirtyFlagsOf(document, "#ownClipped"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  EXPECT_THAT(DirtyFlagsOf(document, "#clipped"), Eq(std::nullopt));
}

// A `<use>` copy is placed by the `<use>`, so moving the copied element's ancestor, editing an
// unrelated element, or moving the copied element of a `<use>` that no clip path or mask holds
// leaves every clipped and masked element alone.
TEST(ReferenceInvalidationTest, EditsThatLeaveTheClipAndMaskContentMarkNoHost) {
  for (const auto& [label, body, edit] :
       std::initializer_list<std::tuple<const char*, std::string_view, void (*)(SVGDocument&)>>{
           {"ancestor transform", kClipAndMaskHosts,
            [](SVGDocument& d) { Translate(d, "#holder", Vector2d(0, 20)); }},
           {"unrelated element", kClipAndMaskHosts,
            [](SVGDocument& d) { Translate(d, "#free", Vector2d(0, 6)); }},
           {"use outside clip and mask", R"svg(
              <defs><clipPath id="clip"><rect width="40" height="40"/></clipPath></defs>
              <circle id="target" cx="20" cy="20" r="8"/>
              <use href="#target" x="40"/>
              <rect id="clipped" y="40" width="30" height="20" clip-path="url(#clip)"/>)svg",
            [](SVGDocument& d) { Translate(d, "#target", Vector2d(6, 0)); }},
       }) {
    SCOPED_TRACE(label);
    SVGDocument document = DrawnDocument(body);
    edit(document);
    InvalidateReferenceDependents(document.unsafeRegistry());
    for (const char* host : kHostsOfTarget) {
      if (document.querySelector(host).has_value()) {
        EXPECT_THAT(DirtyFlagsOf(document, host), Eq(std::nullopt)) << host;
      }
    }
  }
}

// The copy reaches the clipped or masked element through a clip path that clips itself, a clip
// path child that is clipped, a mask inside a mask, a `<use>` of the copied element's group and a
// chain of `<use>` copies.
TEST(ReferenceInvalidationTest, NestedClipAndMaskReferencesRedrawTheHost) {
  SVGDocument document = DrawnDocument(R"svg(
    <defs>
      <clipPath id="inner"><use href="#target"/></clipPath>
      <clipPath id="ownClip" clip-path="url(#inner)"><rect width="96" height="96"/></clipPath>
      <clipPath id="childClip"><rect width="96" height="96" clip-path="url(#inner)"/></clipPath>
      <mask id="innerMask" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <use href="#target"/>
      </mask>
      <mask id="outerMask" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <rect width="96" height="96" fill="white" mask="url(#innerMask)"/>
      </mask>
      <mask id="groupMask" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <use href="#group"/>
      </mask>
      <use id="link" href="#target"/>
      <mask id="chainMask" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
        <use href="#link"/>
      </mask>
    </defs>
    <g id="group"><circle id="target" cx="20" cy="20" r="8" fill="white"/></g>
    <rect id="ownClipHost" y="40" width="30" height="20" clip-path="url(#ownClip)"/>
    <rect id="childClipHost" x="32" y="40" width="30" height="20" clip-path="url(#childClip)"/>
    <rect id="maskInMaskHost" x="64" y="40" width="30" height="20" mask="url(#outerMask)"/>
    <rect id="groupCopyHost" y="62" width="30" height="20" mask="url(#groupMask)"/>
    <rect id="chainHost" x="32" y="62" width="30" height="20" mask="url(#chainMask)"/>)svg");

  Translate(document, "#target", Vector2d(6, 0));
  InvalidateReferenceDependents(document.unsafeRegistry());

  for (const char* host :
       {"#ownClipHost", "#childClipHost", "#maskInMaskHost", "#groupCopyHost", "#chainHost"}) {
    EXPECT_THAT(DirtyFlagsOf(document, host),
                Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)))
        << host;
  }
}

/// \p length clip paths, each clipped by the previous one; the first holds `<use href="#a">`, and
/// when \p cycle is set it is clipped by the last. `#host` is clipped by the last.
std::string ClipPathChain(int length, bool cycle) {
  std::string defs =
      "<defs><clipPath id='c0'" +
      std::string(cycle ? " clip-path='url(#c" + std::to_string(length - 1) + ")'" : "") +
      "><use href='#a'/></clipPath>";
  for (int i = 1; i < length; ++i) {
    defs += "<clipPath id='c" + std::to_string(i) + "' clip-path='url(#c" + std::to_string(i - 1) +
            ")'><rect width='96' height='96'/></clipPath>";
  }
  return defs + "</defs><rect id='a' width='10' height='10' fill='red'/>" +
         "<rect id='host' y='40' width='30' height='20' clip-path='url(#c" +
         std::to_string(length - 1) + ")'/>";
}

/// A chain of \p length `<use>` copies, each copying the previous one, the first copying a group
/// that holds `#a`. When \p cycle is set, the group also holds a copy of the last one. A mask
/// draws the last copy, and `#host` is masked by it.
std::string UseChain(int length, bool cycle) {
  std::string defs =
      "<defs><g id='u0'><rect id='a' width='10' height='10' fill='white'/>" +
      std::string(cycle ? "<use href='#u" + std::to_string(length - 1) + "'/>" : "") + "</g>";
  for (int i = 1; i < length; ++i) {
    defs += "<use id='u" + std::to_string(i) + "' href='#u" + std::to_string(i - 1) + "'/>";
  }
  return defs + "<mask id='m' maskUnits='userSpaceOnUse' x='0' y='0' width='96' height='96'>" +
         "<use href='#u" + std::to_string(length - 1) + "'/></mask></defs>" +
         "<rect id='host' y='40' width='30' height='20' mask='url(#m)'/>";
}

// Each chain is walked once per edit, so the walk stays linear in its length; parsing and drawing
// the documents dominate the time these cases take.
TEST(ReferenceInvalidationTest, LongAndCyclicClipPathChainsReachTheHost) {
  for (const bool cycle : {false, true}) {
    SCOPED_TRACE(cycle ? "cycle" : "chain");
    SVGDocument document = DrawnDocument(ClipPathChain(1000, cycle));
    Translate(document, "#a", Vector2d(6, 0));
    InvalidateReferenceDependents(document.unsafeRegistry());
    EXPECT_THAT(DirtyFlagsOf(document, "#host"),
                Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  }
}

TEST(ReferenceInvalidationTest, LongAndCyclicUseChainsReachTheHost) {
  for (const bool cycle : {false, true}) {
    SCOPED_TRACE(cycle ? "cycle" : "chain");
    SVGDocument document = DrawnDocument(UseChain(1000, cycle));
    Translate(document, "#a", Vector2d(6, 0));
    InvalidateReferenceDependents(document.unsafeRegistry());
    EXPECT_THAT(DirtyFlagsOf(document, "#host"),
                Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  }
}

/// Preparation counters after drawing \p document with \p renderer.
RenderTreeState::Counters DrawAndCount(RendererInterface& renderer, SVGDocument& document) {
  renderer.draw(document);
  return document.unsafeRegistry().ctx().get<RenderTreeState>().counters;
}

/// \p count clip paths, each holding a `<use>` of its own `#t<i>`, with `#h<i>` clipped by it, and
/// an unreferenced `#free` rect beside an unreferenced rect that has no `id`.
std::string ManyClipPathsOfUses(int count) {
  std::string defs = "<defs>";
  std::string body;
  for (int i = 0; i < count; ++i) {
    const std::string n = std::to_string(i);
    defs += "<clipPath id='c" + n + "'><use href='#t" + n + "'/></clipPath>";
    body += "<rect id='t" + n + "' width='4' height='4'/><rect id='h" + n +
            "' y='40' width='4' height='4' clip-path='url(#c" + n + ")'/>";
  }
  return defs + "</defs>" + body +
         "<g><rect class='anonymous' x='80' width='4' height='4'/></g>"
         "<rect id='free' x='88' width='4' height='4'/>";
}

// The map from `<use>` targets to their copies is built only when the edit reaches an element with
// an `id`, and kept while the document is not rebuilt as a whole, so edits that keep the retained
// update do not walk the clip paths again.
TEST(ReferenceInvalidationTest, UnreferencedEditsDoNotRebuildTheUseCopyRelation) {
  SVGDocument document = instantiateSubtree(ManyClipPathsOfUses(200), {}, kCanvasSize);
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  const RenderTreeState::Counters drawn = DrawAndCount(*renderer, document);

  Translate(document, ".anonymous", Vector2d(0, 6));
  const RenderTreeState::Counters anonymous = DrawAndCount(*renderer, document);
  EXPECT_EQ(anonymous.retainedUpdates, drawn.retainedUpdates + 1);
  EXPECT_EQ(anonymous.useCopyRelationBuilds, drawn.useCopyRelationBuilds);

  Translate(document, "#free", Vector2d(0, 6));
  const RenderTreeState::Counters firstWithId = DrawAndCount(*renderer, document);
  EXPECT_EQ(firstWithId.retainedUpdates, anonymous.retainedUpdates + 1);
  EXPECT_EQ(firstWithId.useCopyRelationBuilds, anonymous.useCopyRelationBuilds + 1);

  Translate(document, "#free", Vector2d(0, 12));
  const RenderTreeState::Counters secondWithId = DrawAndCount(*renderer, document);
  EXPECT_EQ(secondWithId.retainedUpdates, firstWithId.retainedUpdates + 1);
  EXPECT_EQ(secondWithId.useCopyRelationBuilds, firstWithId.useCopyRelationBuilds);

  Translate(document, "#t7", Vector2d(2, 0));
  InvalidateReferenceDependents(document.unsafeRegistry());
  EXPECT_THAT(DirtyFlagsOf(document, "#h7"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  EXPECT_THAT(DirtyFlagsOf(document, "#h8"), Eq(std::nullopt));
  EXPECT_EQ(document.unsafeRegistry().ctx().get<RenderTreeState>().counters.useCopyRelationBuilds,
            secondWithId.useCopyRelationBuilds);
}

/// One edit that the retained render-tree update applies.
struct RetainedEditCase {
  const char* name;                     //!< Label for the comparison outputs.
  RendererBackendFeature feature;       //!< Feature the document needs.
  const char* body;                     //!< Document content before the edit.
  void (*edit)(SVGDocument& document);  //!< Edit applied through the DOM.
};

void PrintTo(const RetainedEditCase& value, std::ostream* os) {
  *os << value.name;
}

class ReferenceRetainedUpdateTest : public testing::TestWithParam<RetainedEditCase> {};

// The edit takes the retained update, not the whole-document rebuild, and the frame still matches a
// fresh render of the edited document.
TEST_P(ReferenceRetainedUpdateTest, EditTakesTheRetainedUpdate) {
  const RetainedEditCase& item = GetParam();
  if (!ActiveRendererSupportsFeature(item.feature)) {
    GTEST_SKIP() << "Feature disabled in this configuration";
  }
  SVGDocument document = instantiateSubtree(item.body, {}, kCanvasSize);
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  const RenderTreeState::Counters before = DrawAndCount(*renderer, document);

  item.edit(document);
  const RenderTreeState::Counters after = DrawAndCount(*renderer, document);
  EXPECT_EQ(after.fullRebuilds, before.fullRebuilds);
  EXPECT_EQ(after.retainedUpdates, before.retainedUpdates + 1);

  SVGDocument fresh = instantiateSubtree(item.body, {}, kCanvasSize);
  item.edit(fresh);
  const RendererBitmap retained = SnapshotActiveFrame(*renderer);
  editor::tests::CompareBitmapToBitmap(retained, RenderDocumentWithActiveBackend(fresh), item.name,
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(
    Edits, ReferenceRetainedUpdateTest,
    testing::Values(RetainedEditCase{"feimage_target_moved", RendererBackendFeature::FilterEffects,
                                     R"svg(
          <defs><filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
            <feImage href="#t"/></filter></defs>
          <rect id="t" x="10" y="10" width="20" height="20" fill="#c00"/>
          <rect y="60" width="96" height="36" fill="#ccc" filter="url(#f) saturate(1)"/>)svg",
                                     [](SVGDocument& d) { Translate(d, "#t", Vector2d(14, 3)); }},
                    RetainedEditCase{"textpath_path_opacity", RendererBackendFeature::Text,
                                     R"svg(
          <g id="g"><path id="p" d="M 10 40 L 90 40" stroke="#c00" stroke-width="3"/></g>
          <text font-size="14" fill="#00c"><textPath href="#p">Hello there</textPath></text>)svg",
                                     [](SVGDocument& d) {
                                       d.querySelector("#p")->setAttribute("opacity", "0.4");
                                     }},
                    RetainedEditCase{"textpath_path_ancestor_opacity", RendererBackendFeature::Text,
                                     R"svg(
          <g id="g"><path id="p" d="M 10 40 L 90 40" stroke="#c00" stroke-width="3"/></g>
          <text font-size="14" fill="#00c"><textPath href="#p">Hello there</textPath></text>)svg",
                                     [](SVGDocument& d) {
                                       d.querySelector("#g")->setAttribute("opacity", "0.4");
                                     }}),
    [](const testing::TestParamInfo<RetainedEditCase>& info) {
      return std::string(info.param.name);
    });

/// Text on path `#a` (a curve) beside a straight path `#b`, before any edit.
constexpr std::string_view kTextOnPathA = R"svg(
  <path id="a" d="M 10 70 Q 48 10 86 70" fill="none"/>
  <path id="b" d="M 10 40 L 90 40" fill="none"/>
  <text font-size="12" fill="#00c"><textPath href="#a">Text on a path</textPath></text>)svg";

/// An edit that changes which element the `textPath` resolves to, or removes it, and the markup of
/// the edited document.
struct TextPathTargetCase {
  const char* name;                      //!< Label for the comparison outputs.
  void (*edit)(SVGDocument& document);   //!< Applies the edit to the drawn document.
  std::string_view expected;             //!< The document as authored after the edit.
  std::string_view base = kTextOnPathA;  //!< The document before the edit.
};

void PrintTo(const TextPathTargetCase& value, std::ostream* os) {
  *os << value.name;
}

class TextPathTargetChangeTest : public testing::TestWithParam<TextPathTargetCase> {};

// After a draw, an edit that removes, replaces or retargets the path a `textPath` references
// re-lays out the text: the next frame of the same renderer matches a fresh render of the edited
// document.
TEST_P(TextPathTargetChangeTest, NextFrameMatchesAFreshRender) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    GTEST_SKIP() << "Text is disabled in this configuration";
  }
  const TextPathTargetCase& item = GetParam();
  SVGDocument document = instantiateSubtree(item.base, {}, kCanvasSize);
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  renderer->draw(document);
  const RendererBitmap before = SnapshotActiveFrame(*renderer);

  item.edit(document);
  renderer->draw(document);
  const RendererBitmap retained = SnapshotActiveFrame(*renderer);

  SVGDocument fresh = instantiateSubtree(item.expected, {}, kCanvasSize);
  const RendererBitmap expected = RenderDocumentWithActiveBackend(fresh);
  int premise = -1;
  {
    testing::TestPartResultArray ignored;
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &ignored);
    editor::tests::CompareBitmapToBitmap(before, expected, std::string(item.name) + "-premise",
                                         editor::tests::PixelmatchIdentityParams(), &premise);
  }
  ASSERT_THAT(premise, testing::Gt(0)) << "the edit must change the text layout";
  editor::tests::CompareBitmapToBitmap(retained, expected, item.name,
                                       editor::tests::PixelmatchIdentityParams());
}

// The same edits, as reference invalidation sees them: each one either marks the text for re-layout
// or rebuilds the whole render tree, so a renderer that redraws only dirty elements, such as the
// compositor, re-lays out the text too.
TEST_P(TextPathTargetChangeTest, EditMarksTheTextForRelayout) {
  const TextPathTargetCase& item = GetParam();
  const std::string base = std::string(item.base);
  const std::string marked = base.substr(0, base.find("<text ")) + "<text id=\"follows\" " +
                             base.substr(base.find("<text ") + 6);
  SVGDocument document = DrawnDocument(marked);
  item.edit(document);
  InvalidateReferenceDependents(document.unsafeRegistry());

  const RenderTreeState& state = document.unsafeRegistry().ctx().get<RenderTreeState>();
  if (!state.needsFullRebuild) {
    EXPECT_THAT(DirtyFlagsOf(document, "#follows"),
                Optional(HasDirtyFlags(DirtyFlagsComponent::TextGeometry)));
  }
}

INSTANTIATE_TEST_SUITE_P(
    Edits, TextPathTargetChangeTest,
    testing::Values(
        TextPathTargetCase{"removed", [](SVGDocument& d) { d.querySelector("#a")->remove(); },
                           R"svg(
  <path id="b" d="M 10 40 L 90 40" fill="none"/>
  <text font-size="12" fill="#00c"><textPath href="#a">Text on a path</textPath></text>)svg"},
        TextPathTargetCase{"replaced",
                           [](SVGDocument& d) {
                             SVGElement old = *d.querySelector("#a");
                             SVGPathElement replacement = SVGPathElement::Create(d);
                             replacement.setD("M 10 20 L 90 60");
                             old.parentElement()->replaceChild(replacement, old);
                             replacement.setId("a");
                           },
                           R"svg(
  <path id="a" d="M 10 20 L 90 60"/>
  <path id="b" d="M 10 40 L 90 40" fill="none"/>
  <text font-size="12" fill="#00c"><textPath href="#a">Text on a path</textPath></text>)svg"},
        TextPathTargetCase{"id_moved_to_another_path",
                           [](SVGDocument& d) {
                             d.querySelector("#a")->setId("c");
                             d.querySelector("#b")->setId("a");
                           },
                           R"svg(
  <path id="c" d="M 10 70 Q 48 10 86 70" fill="none"/>
  <path id="a" d="M 10 40 L 90 40" fill="none"/>
  <text font-size="12" fill="#00c"><textPath href="#a">Text on a path</textPath></text>)svg"},
        TextPathTargetCase{"id_removed", [](SVGDocument& d) { d.querySelector("#a")->setId("c"); },
                           R"svg(
  <path id="c" d="M 10 70 Q 48 10 86 70" fill="none"/>
  <path id="b" d="M 10 40 L 90 40" fill="none"/>
  <text font-size="12" fill="#00c"><textPath href="#a">Text on a path</textPath></text>)svg"},
        TextPathTargetCase{"id_added", [](SVGDocument& d) { d.querySelector("#b")->setId("c"); },
                           R"svg(
  <path id="a" d="M 10 70 Q 48 10 86 70" fill="none"/>
  <path id="c" d="M 10 40 L 90 40" fill="none"/>
  <text font-size="12" fill="#00c"><textPath href="#c">Text on a path</textPath></text>)svg",
                           R"svg(
  <path id="a" d="M 10 70 Q 48 10 86 70" fill="none"/>
  <path id="b" d="M 10 40 L 90 40" fill="none"/>
  <text font-size="12" fill="#00c"><textPath href="#c">Text on a path</textPath></text>)svg"}),
    [](const testing::TestParamInfo<TextPathTargetCase>& info) {
      return std::string(info.param.name);
    });

// A text path that stops being laid out, here by moving it inside a `<tspan>` where it places no
// glyphs, keeps the target it recorded. A later `id` edit that retargets its `href` re-lays out the
// text once, and unrelated edits after that leave the text clean.
TEST(ReferenceInvalidationTest, RetargetOfATextPathNoLongerLaidOutInvalidatesOnce) {
  SVGDocument document = instantiateSubtree(R"svg(
    <rect id="r" width="10" height="10" fill="red"/>
    <path id="a" d="M 10 70 Q 48 10 86 70" fill="none"/>
    <text id="t" font-size="12"><tspan id="holder">x</tspan><textPath id="tp" href="#a">Text</textPath></text>)svg",
                                            {}, kCanvasSize);
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  renderer->draw(document);
  document.querySelector("#holder")->appendChild(*document.querySelector("#tp"));
  renderer->draw(document);
  document.querySelector("#a")->setId("c");
  InvalidateReferenceDependents(document.unsafeRegistry());
  EXPECT_THAT(DirtyFlagsOf(document, "#t"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::TextGeometry)));
  renderer->draw(document);

  for (const char* fill : {"blue", "red", "blue"}) {
    SCOPED_TRACE(fill);
    document.querySelector("#r")->setAttribute("fill", fill);
    InvalidateReferenceDependents(document.unsafeRegistry());
    EXPECT_THAT(DirtyFlagsOf(document, "#t"), Eq(std::nullopt));
    renderer->draw(document);
  }
}

TEST(ReferenceInvalidationTest, UseTargetEditRedrawsMarkerHosts) {
  SVGDocument document = DrawnDocument(R"svg(
    <defs>
      <marker id="mk" markerUnits="userSpaceOnUse" markerWidth="24" markerHeight="24"
              overflow="visible">
        <use href="#target"/>
      </marker>
    </defs>
    <path id="start_host" d="M 0 10 L 40 10" fill="none" marker-start="url(#mk)"/>
    <path id="mid_host" d="M 0 20 L 20 20 L 40 20" fill="none" marker-mid="url(#mk)"/>
    <path id="end_host" d="M 0 30 L 40 30" fill="none" marker-end="url(#mk)"/>
    <rect id="unrelated" x="0" y="40" width="10" height="10" fill="gray"/>
    <circle id="target" cx="8" cy="8" r="6" fill="blue"/>)svg");

  document.querySelector("#target")->cast<SVGGraphicsElement>().setTransform(
      Transform2d::Translate(6.0, 0.0));
  InvalidateReferenceDependents(document.unsafeRegistry());

  EXPECT_THAT(DirtyFlagsOf(document, "#start_host"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  EXPECT_THAT(DirtyFlagsOf(document, "#mid_host"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  EXPECT_THAT(DirtyFlagsOf(document, "#end_host"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  EXPECT_THAT(DirtyFlagsOf(document, "#unrelated"), Eq(std::nullopt));
}

TEST(ReferenceInvalidationTest, RepeatedMaskUrlLayersDeduplicateResolutionsAndHostRecords) {
  std::string maskList;
  for (int i = 0; i < 64; ++i) {
    if (i > 0) {
      maskList += ", ";
    }
    maskList += "url(#m)";
  }
  std::string body = R"svg(
    <defs>
      <mask id="m"><rect id="mask_rect" width="16" height="16" fill="white"/></mask>
    </defs>
    <style>rect.masked { mask-image: )svg" +
                     maskList + R"svg(; }</style>
    <rect id="unrelated" width="8" height="8" fill="gray"/>)svg";
  for (int i = 0; i < 16; ++i) {
    body += "<rect id=\"host" + std::to_string(i) +
            R"svg(" class="masked" width="16" height="16" fill="green"/>)svg";
  }

  SVGDocument document = DrawnDocument(body);
  auto& budget = document.unsafeRegistry().ctx().emplace<ReferenceInvalidationBudget>();

  document.querySelector("#mask_rect")->setAttribute("fill", "gray");
  InvalidateReferenceDependents(document.unsafeRegistry());

  EXPECT_FALSE(budget.lastFallbackTriggered);
  // All 16 hosts share one computed style with 64 repeated `url(#m)` layers: only 1 resolution
  // and 16 deduplicated host records (not 16 * 64 = 1024).
  EXPECT_EQ(budget.lastResolutions, 1u);
  EXPECT_EQ(budget.lastHostRecords, 16u);
  for (int i = 0; i < 16; ++i) {
    const std::string selector = "#host" + std::to_string(i);
    EXPECT_THAT(DirtyFlagsOf(document, selector.c_str()),
                Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  }
  EXPECT_THAT(DirtyFlagsOf(document, "#unrelated"), Eq(std::nullopt));
}

TEST(ReferenceInvalidationTest, ClipAndMaskInvalidationBudgetExceededFallsBackToBroadInvalidation) {
  std::string body = "<defs>";
  for (int i = 0; i < 16; ++i) {
    body += "<mask id=\"m" + std::to_string(i) + "\"><rect id=\"mr" + std::to_string(i) +
            R"svg(" width="8" height="8" fill="white"/></mask>)svg";
  }
  body += R"svg(</defs><rect id="unrelated" width="8" height="8" fill="gray"/>)svg";
  for (int i = 0; i < 16; ++i) {
    body += "<rect id=\"host" + std::to_string(i) +
            R"svg(" width="8" height="8" fill="green" style="mask-image: url(#m)svg" +
            std::to_string(i) + ")\"/>";
  }

  SVGDocument document = DrawnDocument(body);
  auto& budget = document.unsafeRegistry().ctx().emplace<ReferenceInvalidationBudget>();
  budget.maximumClipAndMaskWork = 8u;

  document.querySelector("#mr0")->setAttribute("fill", "gray");
  InvalidateReferenceDependents(document.unsafeRegistry());

  EXPECT_TRUE(budget.lastFallbackTriggered);
  EXPECT_THAT(DirtyFlagsOf(document, "#host0"),
              Optional(HasDirtyFlags(DirtyFlagsComponent::ReferencedContent)));
  EXPECT_THAT(DirtyFlagsOf(document, "#unrelated"), Eq(std::nullopt));
  const auto* state = document.unsafeRegistry().ctx().find<RenderTreeState>();
  ASSERT_NE(state, nullptr);
  EXPECT_TRUE(state->needsFullRebuild);
}

}  // namespace
}  // namespace donner::svg::components
