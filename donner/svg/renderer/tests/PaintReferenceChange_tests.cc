/// @file
/// Changing which marker, pattern or mask an element references, or dropping the reference, after
/// the document has rendered renders like a fresh parse of the edited markup.
#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/shadow/OffscreenShadowTreeComponent.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

namespace donner::svg {
namespace {

using testing::Eq;
using testing::Gt;
using testing::Optional;

/// When the edit happens relative to rendering.
enum class Timing {
  FirstFrame,  //!< Before the document is ever drawn.
  Warm,        //!< After one draw, then drawn by a new renderer.
  Retained,    //!< Between two draws of the same renderer.
};

std::ostream& operator<<(std::ostream& os, Timing timing) {
  switch (timing) {
    case Timing::FirstFrame: return os << "FirstFrame";
    case Timing::Warm: return os << "Warm";
    case Timing::Retained: return os << "Retained";
  }
  return os;
}

/// One edit: \c body is drawn, attribute \c property of `#p` is set to \c value with
/// `setAttribute` (or removed when it is null), and the next frame must match a fresh parse of
/// \c expected.
struct EditCase {
  std::string name;      //!< Label for the comparison outputs.
  std::string body;      //!< Document content before the edit.
  const char* property;  //!< Edited attribute of `#p`.
  const char* value;     //!< New value, or nullptr to remove the attribute.
  std::string expected;  //!< Document content as authored with the edit.
};

void PrintTo(const EditCase& value, std::ostream* os) {
  *os << value.name;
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

void ApplyEdit(SVGDocument& document, const EditCase& item) {
  std::optional<SVGElement> target = document.querySelector("#p");
  ASSERT_THAT(target, Optional(testing::_)) << item.name;
  if (item.value != nullptr) {
    target->setAttribute(item.property, item.value);
  } else {
    target->removeAttribute(item.property);
  }
}

class PaintReferenceChangeTest : public testing::TestWithParam<std::tuple<EditCase, Timing>> {};

TEST_P(PaintReferenceChangeTest, EditMatchesAFreshParse) {
  const auto& [item, timing] = GetParam();
  SVGDocument fresh = instantiateSubtree(item.expected);
  const RendererBitmap expected = RenderDocumentWithActiveBackend(fresh);
  {
    SVGDocument unedited = instantiateSubtree(item.body);
    ASSERT_THAT(IdentityMismatchCount(RenderDocumentWithActiveBackend(unedited), expected,
                                      item.name + "-premise"),
                Gt(0))
        << "the edit must change the rendering for this case to detect a stale reference";
  }

  SVGDocument document = instantiateSubtree(item.body);
  std::optional<RendererBitmap> actual;
  switch (timing) {
    case Timing::FirstFrame:
      ApplyEdit(document, item);
      actual = RenderDocumentWithActiveBackend(document);
      break;
    case Timing::Warm:
      (void)RenderDocumentWithActiveBackend(document);
      ApplyEdit(document, item);
      actual = RenderDocumentWithActiveBackend(document);
      break;
    case Timing::Retained: {
      std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
      renderer->draw(document);
      ApplyEdit(document, item);
      renderer->draw(document);
      actual = SnapshotActiveFrame(*renderer);
      break;
    }
  }
  std::ostringstream label;
  label << item.name << "-" << timing;
  editor::tests::CompareBitmapToBitmap(*actual, expected, label.str(),
                                       editor::tests::PixelmatchIdentityParams());
}

/// Two markers: `#red` draws a red square and `#blue` a blue bar, each with its reference point at
/// its center, and a three-vertex path `#p` with \p markers.
std::string MarkedPath(std::string_view markers) {
  return "<defs><marker id='red' markerUnits='userSpaceOnUse' markerWidth='4' markerHeight='4' "
         "refX='2' refY='2'><rect width='4' height='4' fill='red'/></marker><marker id='blue' "
         "markerUnits='userSpaceOnUse' markerWidth='4' markerHeight='4' refX='2' refY='2'><rect "
         "width='1' height='4' fill='blue'/></marker></defs><path d='M3 3 L8 13 L13 3' "
         "fill='none' stroke='black' " +
         std::string(markers) + "/>";
}

/// Two patterns, `#stripes` and `#dots`, and a rect `#p` with \p paint.
std::string PatternPainted(std::string_view paint) {
  return "<defs><pattern id='stripes' patternUnits='userSpaceOnUse' width='4' height='4'><rect "
         "width='2' height='4' fill='blue'/></pattern><pattern id='dots' "
         "patternUnits='userSpaceOnUse' width='4' height='4'><rect width='2' height='2' "
         "fill='green'/></pattern><linearGradient id='fade'><stop offset='0' stop-color='red'/>"
         "<stop offset='1' stop-color='yellow'/></linearGradient></defs><rect x='2' y='2' "
         "width='12' height='12' "
         "stroke-width='2' " +
         std::string(paint) + "/>";
}

/// Two masks, `#left` and `#top`, and a rect `#p` with \p mask.
std::string Masked(std::string_view mask) {
  return "<defs><mask id='left' maskUnits='userSpaceOnUse' x='0' y='0' width='16' height='16'>"
         "<rect width='8' height='16' fill='white'/></mask><mask id='top' "
         "maskUnits='userSpaceOnUse' "
         "x='0' y='0' width='16' height='16'><rect width='16' height='8' "
         "fill='white'/></mask></defs>"
         "<rect x='2' y='2' width='12' height='12' fill='blue' " +
         std::string(mask) + "/>";
}

std::string With(std::string_view property, std::string_view value) {
  return std::string(property) + "='" + std::string(value) + "' id='p'";
}

std::vector<EditCase> EditCases() {
  std::vector<EditCase> cases;
  for (const char* property : {"marker-start", "marker-mid", "marker-end"}) {
    const std::string name(property);
    cases.push_back({name + "-switch", MarkedPath(With(property, "url(#red)")), property,
                     "url(#blue)", MarkedPath(With(property, "url(#blue)"))});
    cases.push_back({name + "-remove", MarkedPath(With(property, "url(#red)")), property, nullptr,
                     MarkedPath("id='p'")});
    cases.push_back({name + "-none", MarkedPath(With(property, "url(#red)")), property, "none",
                     MarkedPath(With(property, "none"))});
  }
  // `marker` is a shorthand property, not a presentation attribute.
  cases.push_back({"marker-shorthand-switch", MarkedPath(With("style", "marker: url(#red)")),
                   "style", "marker: url(#blue)", MarkedPath(With("style", "marker: url(#blue)"))});
  cases.push_back({"fill-pattern-switch", PatternPainted(With("fill", "url(#stripes)")), "fill",
                   "url(#dots)", PatternPainted(With("fill", "url(#dots)"))});
  cases.push_back({"fill-pattern-to-color", PatternPainted(With("fill", "url(#stripes)")), "fill",
                   "red", PatternPainted(With("fill", "red"))});
  cases.push_back({"fill-pattern-to-gradient", PatternPainted(With("fill", "url(#stripes)")),
                   "fill", "url(#fade)", PatternPainted(With("fill", "url(#fade)"))});
  cases.push_back({"stroke-pattern-to-gradient",
                   PatternPainted("fill='none' " + With("stroke", "url(#stripes)")), "stroke",
                   "url(#fade)", PatternPainted("fill='none' " + With("stroke", "url(#fade)"))});
  cases.push_back({"stroke-pattern-switch",
                   PatternPainted("fill='none' " + With("stroke", "url(#stripes)")), "stroke",
                   "url(#dots)", PatternPainted("fill='none' " + With("stroke", "url(#dots)"))});
  cases.push_back({"mask-switch", Masked(With("mask", "url(#left)")), "mask", "url(#top)",
                   Masked(With("mask", "url(#top)"))});
  cases.push_back({"mask-none", Masked(With("mask", "url(#left)")), "mask", "none",
                   Masked(With("mask", "none"))});
  cases.push_back(
      {"mask-remove", Masked(With("mask", "url(#left)")), "mask", nullptr, Masked("id='p'")});
  return cases;
}

std::string CaseName(const testing::TestParamInfo<std::tuple<EditCase, Timing>>& info) {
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

INSTANTIATE_TEST_SUITE_P(Edits, PaintReferenceChangeTest,
                         testing::Combine(testing::ValuesIn(EditCases()),
                                          testing::Values(Timing::FirstFrame, Timing::Warm,
                                                          Timing::Retained)),
                         CaseName);

/// The href of offscreen branch \p branch of \p element, if it has one.
std::optional<RcString> BranchHref(const SVGElement& element, components::ShadowBranchType branch) {
  const auto* offscreen =
      element.unsafeEntityHandle().try_get<components::OffscreenShadowTreeComponent>();
  return offscreen != nullptr ? offscreen->branchHref(branch) : std::nullopt;
}

// An element that stops referencing a marker, pattern or mask keeps no offscreen branch for it, so
// the next rebuild instantiates no content for the old reference.
TEST(PaintReferenceChangeStateTest, DroppedReferencesLeaveNoOffscreenBranch) {
  using components::ShadowBranchType;
  SVGDocument document =
      instantiateSubtree(MarkedPath("marker-start='url(#red)' marker-end='url(#blue)' id='p'") +
                         Masked("mask='url(#left)' stroke='url(#stripes)' id='r'") +
                         PatternPainted("fill='url(#stripes)' id='q'"));
  (void)RenderDocumentWithActiveBackend(document);
  std::optional<SVGElement> path = document.querySelector("#p");
  std::optional<SVGElement> masked = document.querySelector("#r");
  std::optional<SVGElement> filled = document.querySelector("#q");
  ASSERT_THAT(path, Optional(testing::_));
  ASSERT_THAT(masked, Optional(testing::_));
  ASSERT_THAT(filled, Optional(testing::_));
  ASSERT_THAT(BranchHref(*path, ShadowBranchType::OffscreenMarkerStart),
              Optional(RcString("#red")));
  ASSERT_THAT(BranchHref(*path, ShadowBranchType::OffscreenMarkerEnd), Optional(RcString("#blue")));
  ASSERT_THAT(BranchHref(*masked, ShadowBranchType::OffscreenMask), Optional(RcString("#left")));
  ASSERT_THAT(BranchHref(*masked, ShadowBranchType::OffscreenStroke),
              Optional(RcString("#stripes")));
  ASSERT_THAT(BranchHref(*filled, ShadowBranchType::OffscreenFill), Optional(RcString("#stripes")));

  path->setAttribute("marker-start", "none");
  path->setAttribute("marker-end", "url(#missing)");
  masked->setAttribute("mask", "none");
  masked->setAttribute("stroke", "url(#fade)");
  filled->removeAttribute("fill");
  (void)RenderDocumentWithActiveBackend(document);
  EXPECT_THAT(BranchHref(*path, ShadowBranchType::OffscreenMarkerStart), Eq(std::nullopt));
  EXPECT_THAT(BranchHref(*path, ShadowBranchType::OffscreenMarkerEnd), Eq(std::nullopt));
  EXPECT_THAT(BranchHref(*masked, ShadowBranchType::OffscreenMask), Eq(std::nullopt));
  EXPECT_THAT(BranchHref(*masked, ShadowBranchType::OffscreenStroke), Eq(std::nullopt));
  EXPECT_THAT(BranchHref(*filled, ShadowBranchType::OffscreenFill), Eq(std::nullopt));
}

}  // namespace
}  // namespace donner::svg
