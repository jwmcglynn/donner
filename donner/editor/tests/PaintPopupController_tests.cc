#include "donner/editor/PaintPopupController.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "donner/editor/EditorApp.h"

namespace donner::editor {
namespace {

using ::testing::AllOf;
using ::testing::DoubleNear;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::HasSubstr;
using ::testing::Ne;
using ::testing::Not;
using ::testing::Optional;
using ::testing::Pointwise;

constexpr css::RGBA kRed(0xFF, 0x00, 0x00, 0xFF);
constexpr css::RGBA kBlue(0x00, 0x00, 0xFF, 0xFF);
constexpr css::RGBA kWhite(0xFF, 0xFF, 0xFF, 0xFF);
constexpr css::RGBA kBlack(0x00, 0x00, 0x00, 0xFF);
constexpr css::RGBA kGreen(0x00, 0x80, 0x00, 0xFF);

constexpr std::string_view kTwoStops =
    R"svg(<stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/>)svg";

std::string Document(std::string_view body) {
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="60">)svg" +
         std::string(body) + "</svg>";
}

/// A shared gradient used by two rectangles, with three stops.
std::string SharedThreeStopDocument() {
  return Document(R"svg(<defs><linearGradient id="g">)svg"
                  R"svg(<stop offset="0" stop-color="red"/>)svg"
                  R"svg(<stop offset="0.5" stop-color="green"/>)svg"
                  R"svg(<stop offset="1" stop-color="blue"/></linearGradient></defs>)svg"
                  R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                  R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg");
}

/// Offsets of \p stops.
std::vector<double> Offsets(const std::vector<GradientStopDescription>& stops) {
  std::vector<double> offsets;
  for (const GradientStopDescription& stop : stops) {
    offsets.push_back(stop.offset);
  }
  return offsets;
}

class PaintPopupControllerTest : public ::testing::Test {
protected:
  void load(std::string_view source) { ASSERT_TRUE(app_.loadFromString(source)); }

  std::string source() const { return std::string(app_.document().document().source()); }

  std::optional<svg::SVGElement> find(std::string_view id) {
    return app_.document().document().querySelector("#" + std::string(id));
  }

  std::optional<std::string> attribute(std::string_view id, std::string_view name) {
    const std::optional<svg::SVGElement> element = find(id);
    EXPECT_THAT(element, Ne(std::nullopt)) << "missing #" << id << " in\n" << source();
    if (!element.has_value()) {
      return std::nullopt;
    }
    const std::optional<RcString> value = element->getAttribute(name);
    return value.has_value() ? std::optional<std::string>(std::string(std::string_view(*value)))
                             : std::nullopt;
  }

  void select(std::initializer_list<std::string_view> ids,
              PaintProperty property = PaintProperty::Fill) {
    std::vector<svg::SVGElement> selection;
    for (const std::string_view id : ids) {
      const std::optional<svg::SVGElement> element = find(id);
      ASSERT_THAT(element, Ne(std::nullopt)) << "missing #" << id;
      selection.push_back(*element);
    }
    app_.setSelection(std::move(selection));
    popup_.refresh(app_, property);
  }

  /// Apply queued edits and re-read the popup, as the shell does each frame.
  void frame() {
    (void)app_.flushFrame();
    popup_.refresh(app_, popup_.property());
  }

  std::size_t undoCount() const { return app_.undoTimeline().entryCount(); }

  /// Undo the last entry and check that it restores \p before.
  void expectUndoRestores(const std::string& before) {
    app_.undo();
    (void)app_.flushFrame();
    EXPECT_EQ(source(), before);
  }

  const std::vector<GradientStopDescription>& stops() const { return popup_.gradient()->stops; }

  EditorApp app_;
  PaintPopupController popup_;
};

// ---------------------------------------------------------------------------
// Paint type row.
// ---------------------------------------------------------------------------

TEST_F(PaintPopupControllerTest, TypeSwitchesUseDesignDefaultsWithOneUndoStepEach) {
  load(Document(R"svg(<rect id="dark" width="40" height="40" fill="#008000"/>)svg"
                R"svg(<rect id="light" x="50" width="40" height="40" fill="#ffff00"/>)svg"));
  select({"dark"});
  EXPECT_EQ(popup_.kind(), PaintKind::Solid);
  const std::string original = source();

  EXPECT_EQ(popup_.setPaintType(app_, PaintKind::LinearGradient), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), 1u);
  EXPECT_EQ(popup_.kind(), PaintKind::LinearGradient);
  EXPECT_THAT(stops(), ElementsAre(Field(&GradientStopDescription::color, kGreen),
                                   Field(&GradientStopDescription::color, kWhite)));
  EXPECT_THAT(popup_.linearAngleDegrees(), Optional(DoubleNear(0.0, 1e-9)));

  EXPECT_EQ(popup_.setPaintType(app_, PaintKind::RadialGradient), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), 2u);
  EXPECT_EQ(popup_.kind(), PaintKind::RadialGradient);

  // Back to solid keeps the first stop's color.
  EXPECT_EQ(popup_.setPaintType(app_, PaintKind::Solid), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), 3u);
  EXPECT_EQ(popup_.kind(), PaintKind::Solid);
  EXPECT_THAT(popup_.description().paint.elements,
              ElementsAre(Field(&ElementPaint::color, Optional(css::Color(kGreen)))));
  EXPECT_THAT(source(), Not(HasSubstr("Gradient")));

  // A light color fades to black.
  select({"light"});
  EXPECT_EQ(popup_.setPaintType(app_, PaintKind::LinearGradient), PaintEditResult::Applied);
  frame();
  EXPECT_THAT(stops(),
              ElementsAre(Field(&GradientStopDescription::color, css::RGBA(0xFF, 0xFF, 0x00, 0xFF)),
                          Field(&GradientStopDescription::color, kBlack)));

  for (int i = 0; i < 4; ++i) {
    app_.undo();
    (void)app_.flushFrame();
  }
  EXPECT_EQ(source(), original);
}

TEST_F(PaintPopupControllerTest, MultiSelectionGetsOneGradientPerObject) {
  load(Document(R"svg(<rect id="a" width="40" height="40" fill="red"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="blue"/>)svg"));
  select({"a", "b"});
  EXPECT_EQ(popup_.kind(), PaintKind::Solid);

  EXPECT_EQ(popup_.setPaintType(app_, PaintKind::LinearGradient), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), 1u);
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_EQ(attribute("b", "style"), "fill: url(#b-fill)");
  select({"b"});
  EXPECT_THAT(stops(), ElementsAre(Field(&GradientStopDescription::color, kBlue),
                                   Field(&GradientStopDescription::color, kWhite)));
}

TEST_F(PaintPopupControllerTest, MixedSelectionLightsNoTypeAndAppliesTheChosenTypeToAll) {
  load(Document(R"svg(<defs><radialGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</radialGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="none"/>)svg"));
  select({"a", "b"});
  EXPECT_EQ(popup_.kind(), PaintKind::Mixed);
  EXPECT_FALSE(popup_.gradientEditable());

  EXPECT_EQ(popup_.setPaintType(app_, PaintKind::Solid), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), 1u);
  select({"a"});
  EXPECT_EQ(popup_.kind(), PaintKind::Solid);
  select({"b"});
  EXPECT_EQ(popup_.kind(), PaintKind::Solid);
}

// ---------------------------------------------------------------------------
// The sharing rule, through the popup.
// ---------------------------------------------------------------------------

TEST_F(PaintPopupControllerTest, EditingOneOfTwoUsersForksTheGradient) {
  load(SharedThreeStopDocument());
  select({"a"});
  popup_.selectStop(1);

  EXPECT_EQ(popup_.setSelectedStopColor(app_, kRed), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), 1u);
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_EQ(attribute("b", "fill"), "url(#g)");
  EXPECT_THAT(stops(), ElementsAre(Field(&GradientStopDescription::color, kRed),
                                   Field(&GradientStopDescription::color, kRed),
                                   Field(&GradientStopDescription::color, kBlue)));
  select({"b"});
  EXPECT_THAT(stops(), ElementsAre(Field(&GradientStopDescription::color, kRed),
                                   Field(&GradientStopDescription::color, kGreen),
                                   Field(&GradientStopDescription::color, kBlue)));
}

TEST_F(PaintPopupControllerTest, EditingWithAllUsersSelectedEditsInPlace) {
  load(SharedThreeStopDocument());
  select({"a", "b"});
  EXPECT_EQ(popup_.kind(), PaintKind::LinearGradient);
  popup_.selectStop(1);

  EXPECT_EQ(popup_.setSelectedStopColor(app_, kRed), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), 1u);
  EXPECT_EQ(attribute("a", "fill"), "url(#g)");
  EXPECT_EQ(attribute("b", "fill"), "url(#g)");
  EXPECT_EQ(find("a-fill"), std::nullopt);
  EXPECT_EQ(stops()[1].color, kRed);
}

TEST_F(PaintPopupControllerTest, StylesheetPaintGetsAnInlineStyle) {
  load(Document(R"svg(<style>.g { fill: url(#g) }</style>)svg"
                R"svg(<defs><linearGradient id="g">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" class="g" width="40" height="40"/>)svg"));
  select({"a"});
  EXPECT_EQ(popup_.kind(), PaintKind::LinearGradient);
  popup_.selectStop(0);

  EXPECT_EQ(popup_.setSelectedStopColor(app_, kGreen), PaintEditResult::Applied);
  frame();
  // A rule could match other elements later, so the edit forks onto the element's inline style.
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_THAT(source(), HasSubstr(".g { fill: url(#g) }"));
  EXPECT_EQ(stops()[0].color, kGreen);
}

// ---------------------------------------------------------------------------
// Ramp editing.
// ---------------------------------------------------------------------------

TEST_F(PaintPopupControllerTest, StopDragIsOneUndoStepAndKeepsTheStopSelected) {
  load(SharedThreeStopDocument());
  select({"a", "b"});
  const std::string before = source();

  ASSERT_TRUE(popup_.beginStopDrag(app_, 0));
  for (const double offset : {0.2, 0.4, 0.6, 0.8}) {
    EXPECT_EQ(popup_.dragStop(app_, offset, /*detached=*/false), PaintEditResult::Applied);
    frame();
  }
  EXPECT_EQ(undoCount(), 0u);
  EXPECT_EQ(popup_.endStopDrag(app_), PaintEditResult::NoChange);
  frame();

  EXPECT_EQ(undoCount(), 1u);
  EXPECT_THAT(app_.undoTimeline().nextUndoLabel(), Optional(kMoveGradientStopLabel));
  // The red stop passed the green one and is now second.
  EXPECT_THAT(Offsets(stops()), Pointwise(DoubleNear(1e-6), {0.5, 0.8, 1.0}));
  EXPECT_EQ(stops()[1].color, kRed);
  EXPECT_THAT(popup_.selectedStop(), Optional(1u));
  expectUndoRestores(before);
}

TEST_F(PaintPopupControllerTest, StopDraggedOffTheRampIsRemovedInOneUndoStep) {
  load(SharedThreeStopDocument());
  select({"a", "b"});
  const std::string before = source();

  ASSERT_TRUE(popup_.beginStopDrag(app_, 1));
  EXPECT_EQ(popup_.dragStop(app_, 0.7, /*detached=*/false), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(popup_.dragStop(app_, 0.7, /*detached=*/true), PaintEditResult::NoChange);
  EXPECT_TRUE(popup_.dragDetached());
  EXPECT_EQ(popup_.endStopDrag(app_), PaintEditResult::Applied);
  frame();

  EXPECT_EQ(undoCount(), 1u);
  EXPECT_THAT(app_.undoTimeline().nextUndoLabel(), Optional(kRemoveGradientStopLabel));
  EXPECT_THAT(stops(), ElementsAre(Field(&GradientStopDescription::color, kRed),
                                   Field(&GradientStopDescription::color, kBlue)));
  EXPECT_EQ(popup_.selectedStop(), std::nullopt);
  expectUndoRestores(before);
}

TEST_F(PaintPopupControllerTest, GradientKeepsTwoStops) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  const std::string before = source();

  ASSERT_TRUE(popup_.beginStopDrag(app_, 0));
  EXPECT_EQ(popup_.dragStop(app_, 0.0, /*detached=*/true), PaintEditResult::NoChange);
  EXPECT_EQ(popup_.endStopDrag(app_), PaintEditResult::NoChange);
  frame();
  EXPECT_EQ(popup_.removeStop(app_, 0), PaintEditResult::InvalidRequest);
  frame();
  EXPECT_EQ(undoCount(), 0u);
  EXPECT_EQ(source(), before);
}

TEST_F(PaintPopupControllerTest, AddAndRemoveStopAreOneUndoStepEach) {
  load(SharedThreeStopDocument());
  select({"a", "b"});

  EXPECT_EQ(popup_.addStop(app_, 0.25), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), 1u);
  EXPECT_THAT(Offsets(stops()), Pointwise(DoubleNear(1e-6), {0.0, 0.25, 0.5, 1.0}));
  EXPECT_THAT(popup_.selectedStop(), Optional(1u));

  EXPECT_EQ(popup_.removeStop(app_, 1), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), 2u);
  EXPECT_THAT(Offsets(stops()), Pointwise(DoubleNear(1e-6), {0.0, 0.5, 1.0}));
}

TEST_F(PaintPopupControllerTest, ContinuousColorEditIsOneUndoStep) {
  load(SharedThreeStopDocument());
  select({"a", "b"});
  popup_.selectStop(2);
  const std::string before = source();

  popup_.beginContinuousEdit(app_, "Change stop color");
  for (const std::uint8_t red : {0x20, 0x40, 0x60}) {
    EXPECT_EQ(popup_.setSelectedStopColor(app_, css::RGBA(red, 0x00, 0xFF, 0xFF)),
              PaintEditResult::Applied);
    frame();
  }
  EXPECT_EQ(popup_.setSelectedStopOpacity(app_, 0.5), PaintEditResult::Applied);
  frame();
  popup_.endContinuousEdit(app_);
  frame();

  EXPECT_EQ(undoCount(), 1u);
  EXPECT_EQ(stops()[2].color, css::RGBA(0x60, 0x00, 0xFF, 0xFF));
  EXPECT_EQ(stops()[2].opacity, 0.5);
  expectUndoRestores(before);
}

TEST_F(PaintPopupControllerTest, PositionFieldReordersAndFollowsTheStop) {
  load(SharedThreeStopDocument());
  select({"a", "b"});
  popup_.selectStop(0);

  EXPECT_EQ(popup_.setSelectedStopOffset(app_, 0.75), PaintEditResult::Applied);
  frame();
  EXPECT_THAT(Offsets(stops()), Pointwise(DoubleNear(1e-6), {0.5, 0.75, 1.0}));
  EXPECT_THAT(popup_.selectedStop(), Optional(1u));
  EXPECT_EQ(stops()[1].color, kRed);
}

TEST_F(PaintPopupControllerTest, StopEditsKeepTheirCapturedStopAfterSelectionChanges) {
  load(SharedThreeStopDocument());
  select({"a"});
  popup_.selectStop(2);
  const GradientStopDescription capturedStop = stops()[2];

  EXPECT_THAT(popup_.addStop(app_, 0.25), Eq(PaintEditResult::Applied));
  frame();
  ASSERT_THAT(popup_.selectedStop(), Optional(1u));
  ASSERT_THAT(stops()[1].element, Optional(testing::_));
  const svg::SVGElement newlySelectedStop = *stops()[1].element;

  EXPECT_THAT(popup_.beginContinuousEdit(app_, "Edit captured stop"), testing::IsTrue());
  EXPECT_THAT(popup_.setStopColor(app_, capturedStop, kGreen), Eq(PaintEditResult::Applied));
  frame();
  EXPECT_THAT(popup_.setStopOpacity(app_, capturedStop, 0.5), Eq(PaintEditResult::Applied));
  frame();
  EXPECT_THAT(popup_.setStopOffset(app_, capturedStop, 0.1), Eq(PaintEditResult::Applied));
  frame();
  popup_.endContinuousEdit(app_);
  frame();

  ASSERT_THAT(popup_.selectedStop(), Optional(2u));
  EXPECT_THAT(stops()[*popup_.selectedStop()].element, Eq(newlySelectedStop));
  const auto edited = std::find_if(stops().begin(), stops().end(), [](const auto& stop) {
    return std::abs(stop.offset - 0.1) < 1e-6 && stop.color == kGreen &&
           std::abs(stop.opacity - 0.5) < 1e-6;
  });
  ASSERT_THAT(edited, testing::Ne(stops().end()));
  EXPECT_THAT(edited->offset, testing::DoubleNear(0.1, 1e-6));
  EXPECT_THAT(edited->color, Eq(kGreen));
  EXPECT_THAT(edited->opacity, testing::DoubleNear(0.5, 1e-6));
  EXPECT_THAT(undoCount(), Eq(2u));
}

TEST_F(PaintPopupControllerTest, StopIdentitySurvivesReverseAndRemovalReconstruction) {
  load(SharedThreeStopDocument());
  select({"a"});
  const GradientStopDescription originalFirst = stops().front();

  EXPECT_THAT(popup_.reverse(app_), Eq(PaintEditResult::Applied));
  frame();
  EXPECT_THAT(popup_.setStopOpacity(app_, originalFirst, 0.4), Eq(PaintEditResult::Applied));
  frame();
  const auto reversed = std::find_if(stops().begin(), stops().end(), [](const auto& stop) {
    return std::abs(stop.offset - 1.0) < 1e-6 && std::abs(stop.opacity - 0.4) < 1e-6;
  });
  ASSERT_THAT(reversed, testing::Ne(stops().end()));

  const GradientStopDescription retained = stops().back();
  EXPECT_THAT(popup_.removeStop(app_, 1), Eq(PaintEditResult::Applied));
  frame();
  EXPECT_THAT(popup_.setStopColor(app_, retained, kBlue), Eq(PaintEditResult::Applied));
  frame();
  const auto recolored = std::ranges::find_if(stops(), [](const auto& stop) {
    return stop.color == kBlue && std::abs(stop.opacity - 0.4) < 1e-6;
  });
  EXPECT_THAT(recolored, testing::Ne(stops().end()));
}

TEST_F(PaintPopupControllerTest, UnrelatedStopReconstructionInvalidatesCapturedIdentity) {
  load(SharedThreeStopDocument());
  select({"a"});
  const GradientStopDescription captured = stops().front();

  EXPECT_THAT(ReverseGradient(app_, PaintProperty::Fill), Eq(PaintEditResult::Applied));
  frame();
  EXPECT_THAT(popup_.setStopColor(app_, captured, kGreen), Eq(PaintEditResult::InvalidRequest));
}

TEST_F(PaintPopupControllerTest, ReverseAngleSpreadAndFocalPoint) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg"
                R"svg(<stop offset="0" stop-color="red"/>)svg"
                R"svg(<stop offset="0.25" stop-color="green"/>)svg"
                R"svg(<stop offset="1" stop-color="blue"/></linearGradient>)svg"
                R"svg(<radialGradient id="r" cx="0.5" cy="0.5" r="0.5">)svg" +
                std::string(kTwoStops) +
                R"svg(</radialGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#r)"/>)svg"));
  select({"a"});
  popup_.selectStop(1);

  EXPECT_EQ(popup_.reverse(app_), PaintEditResult::Applied);
  frame();
  EXPECT_THAT(Offsets(stops()), Pointwise(DoubleNear(1e-6), {0.0, 0.75, 1.0}));
  EXPECT_THAT(popup_.selectedStop(), Optional(1u));
  EXPECT_EQ(stops()[1].color, kGreen);

  EXPECT_THAT(popup_.linearAngleDegrees(), Optional(DoubleNear(0.0, 1e-9)));
  EXPECT_EQ(popup_.setLinearAngle(app_, 90.0), PaintEditResult::Applied);
  frame();
  EXPECT_THAT(popup_.linearAngleDegrees(), Optional(DoubleNear(90.0, 1e-9)));
  ASSERT_THAT(popup_.gradient()->linearEndpoints, Ne(std::nullopt));
  EXPECT_THAT(popup_.gradient()->linearEndpoints->first.x, DoubleNear(0.5, 1e-9));
  EXPECT_THAT(popup_.gradient()->linearEndpoints->first.y, DoubleNear(-0.5, 1e-9));

  EXPECT_EQ(popup_.setSpreadMethod(app_, svg::GradientSpreadMethod::Repeat),
            PaintEditResult::Applied);
  frame();
  EXPECT_EQ(popup_.gradient()->spreadMethod, svg::GradientSpreadMethod::Repeat);
  EXPECT_EQ(undoCount(), 3u);

  select({"b"});
  EXPECT_EQ(popup_.gradient()->radialGeometry->focal, std::nullopt);
  EXPECT_EQ(popup_.setRadialFocalPoint(app_, Vector2d(0.25, 0.5)), PaintEditResult::Applied);
  frame();
  EXPECT_THAT(popup_.gradient()->radialGeometry->focal, Optional(Vector2d(0.25, 0.5)));
  EXPECT_EQ(popup_.gradient()->radialGeometry->center, Vector2d(0.5, 0.5));
  EXPECT_EQ(undoCount(), 4u);
}

// ---------------------------------------------------------------------------
// Read-only states.
// ---------------------------------------------------------------------------

TEST_F(PaintPopupControllerTest, ReadOnlyStatesOfferTheirAction) {
  load(Document(R"svg(<style>#important { fill: red !important }</style>)svg"
                R"svg(<defs><linearGradient id="g" href="#h">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient><linearGradient id="h" href="#g"/>)svg"
                R"svg(<g id="shape"><rect width="10" height="10" fill="blue"/></g></defs>)svg"
                R"svg(<rect id="important" width="40" height="40"/>)svg"
                R"svg(<rect id="cycle" x="50" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<use id="instance" href="#shape" y="45"/>)svg"));

  select({"important"});
  EXPECT_EQ(popup_.kind(), PaintKind::ReadOnly);
  EXPECT_EQ(popup_.readOnlyAction(), PaintReadOnlyAction::None);
  EXPECT_THAT(PaintReadOnlyReasonText(*popup_.description().paint.readOnlyReason),
              HasSubstr("!important"));

  select({"cycle"});
  EXPECT_EQ(popup_.readOnlyAction(), PaintReadOnlyAction::MakeLocalCopy);
  EXPECT_FALSE(popup_.gradientEditable());
  // The ramp still shows the read-only gradient.
  ASSERT_THAT(popup_.gradient(), Ne(std::nullopt));
  EXPECT_EQ(popup_.gradient()->stops.size(), 2u);
  EXPECT_EQ(popup_.makeLocalCopy(app_), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), 1u);
  EXPECT_EQ(popup_.kind(), PaintKind::LinearGradient);
  EXPECT_TRUE(popup_.gradientEditable());

  select({"instance"});
  EXPECT_EQ(popup_.readOnlyAction(), PaintReadOnlyAction::EditDefinition);
  EXPECT_TRUE(popup_.editDefinition(app_));
  ASSERT_THAT(app_.editingScope(), Ne(std::nullopt));
  EXPECT_EQ(app_.editingScope()->id(), "shape");
}

TEST_F(PaintPopupControllerTest, ExternalTemplateOffersALocalCopy) {
  load(Document(R"svg(<defs><linearGradient id="g" href="other.svg#base">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="direct" x="50" width="40" height="40" )svg"
                R"svg(fill="url(other.svg#g) red"/>)svg"));
  select({"a"});
  EXPECT_EQ(popup_.readOnlyAction(), PaintReadOnlyAction::MakeLocalCopy);
  select({"direct"});
  EXPECT_EQ(popup_.readOnlyAction(), PaintReadOnlyAction::None);
}

// ---------------------------------------------------------------------------
// Ramp preview.
// ---------------------------------------------------------------------------

TEST_F(PaintPopupControllerTest, RampPreviewShowsTheStopsAsTheyRender) {
  const std::vector<GradientStopDescription> input = {
      {.offset = 0.0, .color = kRed, .opacity = 0.5},
      {.offset = 0.4, .color = css::RGBA(0x00, 0x00, 0xFF, 0x80), .opacity = 1.0},
      {.offset = 1.0, .color = kGreen, .opacity = 1.0},
  };
  load(GradientRampPreviewSvg(input, Vector2d(240.0, 22.0)));
  select({"ramp"});

  EXPECT_EQ(popup_.kind(), PaintKind::LinearGradient);
  // Color alpha folds into the stop opacity.
  EXPECT_THAT(
      stops(),
      ElementsAre(AllOf(Field(&GradientStopDescription::offset, 0.0),
                        Field(&GradientStopDescription::color, kRed),
                        Field(&GradientStopDescription::opacity, 0.5)),
                  AllOf(Field(&GradientStopDescription::offset, DoubleNear(0.4, 1e-6)),
                        Field(&GradientStopDescription::color, kBlue),
                        Field(&GradientStopDescription::opacity, DoubleNear(128.0 / 255.0, 1e-6))),
                  AllOf(Field(&GradientStopDescription::offset, 1.0),
                        Field(&GradientStopDescription::color, kGreen),
                        Field(&GradientStopDescription::opacity, 1.0))));
}

// ---------------------------------------------------------------------------
// Default paint.
// ---------------------------------------------------------------------------

TEST_F(PaintPopupControllerTest, DefaultPaintRestoresWhiteFillAndBlackStrokeInOneUndoStep) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)" stroke="red"/>)svg"));
  select({"a"});
  const std::string before = source();

  EXPECT_EQ(popup_.applyDefaultPaint(app_, [this] { (void)app_.flushFrame(); }),
            PaintEditResult::Applied);
  frame();

  EXPECT_EQ(undoCount(), 1u);
  EXPECT_EQ(app_.activePaintStyle().fill, "#ffffff");
  EXPECT_EQ(app_.activePaintStyle().stroke, "#000000");
  EXPECT_THAT(attribute("a", "style"), Optional(HasSubstr("fill: #ffffff")));
  EXPECT_THAT(attribute("a", "style"), Optional(HasSubstr("stroke: #000000")));
  // The gradient lost its only user.
  EXPECT_EQ(find("g"), std::nullopt);
  expectUndoRestores(before);
}

// ---------------------------------------------------------------------------
// Gestures that outlive their stop or their document.
// ---------------------------------------------------------------------------

// Undo in the middle of a stop drag closes the drag's undo step first and undoes it, so later
// edits keep their own undo steps.
TEST_F(PaintPopupControllerTest, UndoDuringAStopDragUndoesTheDragSoFar) {
  load(SharedThreeStopDocument());
  select({"a", "b"});
  const std::string before = source();
  const std::size_t entriesBefore = undoCount();
  ASSERT_TRUE(popup_.beginStopDrag(app_, 1));
  EXPECT_EQ(popup_.dragStop(app_, 0.8, /*detached=*/false), PaintEditResult::Applied);
  frame();

  app_.undo();
  frame();
  EXPECT_EQ(source(), before);
  EXPECT_FALSE(app_.undoGestureOpen());
  EXPECT_FALSE(popup_.draggingStop());
  // The timeline keeps undone entries: the drag so far is one entry and its undo another.
  EXPECT_EQ(undoCount(), entriesBefore + 2u);

  EXPECT_EQ(popup_.reverse(app_), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), entriesBefore + 3u) << "the reverse records its own step";
  EXPECT_THAT(app_.undoTimeline().nextUndoLabel(), Optional(Ne(kMoveGradientStopLabel)));
  expectUndoRestores(before);
}

// A drag whose stop disappears, here removed by another caller, ends its undo step, so closing the
// popup afterwards leaves no gesture open.
TEST_F(PaintPopupControllerTest, DragOfAStopThatDisappearsEndsItsUndoStep) {
  load(SharedThreeStopDocument());
  select({"a", "b"});
  ASSERT_TRUE(popup_.beginStopDrag(app_, 2));
  EXPECT_EQ(RemoveGradientStop(app_, PaintProperty::Fill, 0), PaintEditResult::Applied);
  frame();
  EXPECT_FALSE(popup_.draggingStop());
  EXPECT_FALSE(app_.undoGestureOpen());

  EXPECT_EQ(popup_.endStopDrag(app_), PaintEditResult::InvalidRequest);
  const std::size_t entries = undoCount();
  EXPECT_EQ(popup_.reverse(app_), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(undoCount(), entries + 1u);
}

// Loading a document drops the editor's open gesture; the popup's next slider drag opens a new
// one instead of recording a step per change.
TEST_F(PaintPopupControllerTest, ContinuousEditAfterAReloadIsOneUndoStep) {
  load(SharedThreeStopDocument());
  select({"a", "b"});
  popup_.selectStop(0);
  popup_.beginContinuousEdit(app_, "Change stop opacity");
  EXPECT_EQ(popup_.setSelectedStopOpacity(app_, 0.5), PaintEditResult::Applied);
  frame();

  load(SharedThreeStopDocument());
  select({"a", "b"});
  popup_.selectStop(0);
  const std::size_t entries = undoCount();
  popup_.beginContinuousEdit(app_, "Change stop opacity");
  for (const double opacity : {0.6, 0.4}) {
    EXPECT_EQ(popup_.setSelectedStopOpacity(app_, opacity), PaintEditResult::Applied);
    frame();
  }
  popup_.endContinuousEdit(app_);
  frame();
  EXPECT_EQ(undoCount(), entries + 1u);
}

// A drag that forks a gradient shared with an object outside the selection forks once, then moves
// the copy's stop, as one undo step that leaves the other object untouched.
TEST_F(PaintPopupControllerTest, StopDragOnOneOfTwoUsersForksOnceInOneUndoStep) {
  load(SharedThreeStopDocument());
  select({"a"});
  const std::string before = source();
  const std::size_t entries = undoCount();
  ASSERT_TRUE(popup_.beginStopDrag(app_, 1));
  for (const double offset : {0.6, 0.7, 0.8}) {
    EXPECT_EQ(popup_.dragStop(app_, offset, /*detached=*/false), PaintEditResult::Applied);
    frame();
  }
  EXPECT_EQ(popup_.endStopDrag(app_), PaintEditResult::NoChange);
  frame();
  EXPECT_EQ(undoCount(), entries + 1u);
  EXPECT_THAT(attribute("b", "fill"), Optional(std::string("url(#g)")));
  EXPECT_THAT(Offsets(stops()), Pointwise(DoubleNear(1e-6), {0.0, 0.8, 1.0}));
  EXPECT_EQ(popup_.description().paint.sharedGradient->id(), "a-fill");
  EXPECT_THAT(source(), HasSubstr(R"svg(<stop offset="0.5" stop-color="green"/>)svg"))
      << "the original keeps its stop";
  expectUndoRestores(before);
}

// Objects that show different gradients share no stops or geometry: the ramp is mixed, stop and
// geometry edits are refused, and a type switch still applies to all.
TEST_F(PaintPopupControllerTest, DifferentGradientsSelectedRefuseStopAndGeometryEdits) {
  load(
      Document(R"svg(<defs><linearGradient id="g1">)svg" + std::string(kTwoStops) +
               R"svg(</linearGradient><linearGradient id="g2" x2="0" y2="1">)svg"
               R"svg(<stop offset="0" stop-color="green"/><stop offset="0.3" stop-color="red"/>)svg"
               R"svg(<stop offset="1" stop-color="blue"/></linearGradient></defs>)svg"
               R"svg(<rect id="a" width="40" height="40" fill="url(#g1)"/>)svg"
               R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g2)"/>)svg"));
  select({"a", "b"});
  const std::string before = source();
  EXPECT_EQ(popup_.kind(), PaintKind::LinearGradient);
  EXPECT_FALSE(popup_.gradientEditable());
  EXPECT_EQ(popup_.addStop(app_, 0.5), PaintEditResult::InvalidRequest);
  EXPECT_FALSE(popup_.beginStopDrag(app_, 0));
  popup_.selectStop(0);
  EXPECT_EQ(popup_.selectedStop(), std::nullopt);
  EXPECT_EQ(popup_.setSelectedStopOffset(app_, 0.2), PaintEditResult::InvalidRequest);
  EXPECT_EQ(popup_.removeStop(app_, 0), PaintEditResult::InvalidRequest);
  EXPECT_EQ(popup_.setLinearAngle(app_, 45.0), PaintEditResult::InvalidRequest);
  EXPECT_EQ(popup_.reverse(app_), PaintEditResult::InvalidRequest);
  frame();
  EXPECT_EQ(source(), before);

  EXPECT_EQ(popup_.setPaintType(app_, PaintKind::RadialGradient), PaintEditResult::Applied);
  frame();
  EXPECT_EQ(popup_.kind(), PaintKind::RadialGradient);
}

// A gradient keeps two stops, so pulling one of two stops off the ramp shows no removal.
TEST_F(PaintPopupControllerTest, StopOfATwoStopGradientIsNeverShownAsLeaving) {
  load(Document(
      R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  ASSERT_TRUE(popup_.beginStopDrag(app_, 0));
  EXPECT_EQ(popup_.dragStop(app_, 0.2, /*detached=*/true), PaintEditResult::NoChange);
  EXPECT_FALSE(popup_.dragDetached());
  EXPECT_EQ(popup_.endStopDrag(app_), PaintEditResult::NoChange);
  frame();
  EXPECT_THAT(stops(), testing::SizeIs(2));
}

// The selected stop belongs to the objects it was selected on.
TEST_F(PaintPopupControllerTest, SelectingOtherObjectsClearsTheSelectedStop) {
  load(Document(R"svg(<defs><linearGradient id="g1">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient><linearGradient id="g2">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g1)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g2)"/>)svg"));
  select({"a"});
  popup_.selectStop(1);
  ASSERT_THAT(popup_.selectedStop(), Optional(1u));
  select({"a"});
  EXPECT_THAT(popup_.selectedStop(), Optional(1u)) << "a re-read keeps it";
  select({"b"});
  EXPECT_EQ(popup_.selectedStop(), std::nullopt);
}

// After undo ends the popup's gesture, releasing the control leaves a gesture opened elsewhere
// alone.
TEST_F(PaintPopupControllerTest, EndingAnUndoneGestureLeavesAnotherGestureOpen) {
  load(SharedThreeStopDocument());
  select({"a", "b"});
  popup_.selectStop(0);
  popup_.beginContinuousEdit(app_, "Change stop opacity");
  ASSERT_TRUE(popup_.beginStopDrag(app_, 0));
  EXPECT_EQ(popup_.setSelectedStopOpacity(app_, 0.5), PaintEditResult::Applied);
  (void)app_.flushFrame();
  app_.undo();
  (void)app_.flushFrame();

  app_.beginUndoGesture("Other gesture");
  EXPECT_EQ(popup_.endStopDrag(app_), PaintEditResult::InvalidRequest);
  popup_.endContinuousEdit(app_);
  EXPECT_TRUE(app_.undoGestureOpen());
  app_.endUndoGesture();
}

// A drag belongs to the objects it started on: selecting others ends it and its undo step.
TEST_F(PaintPopupControllerTest, SelectingOtherObjectsEndsAStopDrag) {
  load(Document(R"svg(<defs><linearGradient id="g1">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient><linearGradient id="g2">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g1)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g2)"/>)svg"));
  select({"a"});
  ASSERT_TRUE(popup_.beginStopDrag(app_, 0));
  select({"b"});
  EXPECT_FALSE(popup_.draggingStop());
  EXPECT_FALSE(app_.undoGestureOpen());
  const std::string before = source();
  EXPECT_EQ(popup_.dragStop(app_, 0.4, /*detached=*/false), PaintEditResult::InvalidRequest);
  frame();
  EXPECT_EQ(source(), before);
}

// A slider edit inside a gesture opened elsewhere leaves that gesture for its owner to end.
TEST_F(PaintPopupControllerTest, ContinuousEditInsideAnotherGestureLeavesItOpen) {
  load(SharedThreeStopDocument());
  select({"a", "b"});
  popup_.selectStop(0);
  app_.beginUndoGesture("Other gesture");
  popup_.beginContinuousEdit(app_, "Change stop opacity");
  EXPECT_EQ(popup_.setSelectedStopOpacity(app_, 0.5), PaintEditResult::Applied);
  frame();
  popup_.endContinuousEdit(app_);
  EXPECT_TRUE(app_.undoGestureOpen());
  app_.endUndoGesture();
}

// A slider edit belongs to the objects it started on: selecting others ends it and its undo step,
// and the slider cannot start another edit until it is released.
TEST_F(PaintPopupControllerTest, SelectingOtherObjectsEndsAContinuousEdit) {
  load(Document(R"svg(<defs><linearGradient id="g1">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient><linearGradient id="g2">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g1)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g2)"/>)svg"));
  select({"a"});
  popup_.beginContinuousEdit(app_, "Change gradient angle");
  ASSERT_TRUE(app_.undoGestureOpen());
  select({"b"});
  EXPECT_FALSE(popup_.continuousEditOpen());
  EXPECT_FALSE(app_.undoGestureOpen());

  popup_.beginContinuousEdit(app_, "Change gradient angle");
  EXPECT_FALSE(popup_.continuousEditOpen());
  EXPECT_FALSE(app_.undoGestureOpen());

  popup_.endContinuousEdit(app_);
  popup_.beginContinuousEdit(app_, "Change gradient angle");
  EXPECT_TRUE(popup_.continuousEditOpen());
  popup_.endContinuousEdit(app_);
}

// Only the control whose edit a selection change ended is held back; other controls still edit.
TEST_F(PaintPopupControllerTest, ADroppedContinuousEditBlocksOnlyItsOwnControl) {
  load(Document(R"svg(<defs><linearGradient id="g1">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient><linearGradient id="g2">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g1)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g2)"/>)svg"));
  select({"a"});
  constexpr std::uint32_t kStopOpacity = 7;
  constexpr std::uint32_t kAngle = 9;
  EXPECT_TRUE(popup_.beginContinuousEdit(app_, "Change stop opacity", kStopOpacity));
  select({"b"});
  EXPECT_FALSE(popup_.beginContinuousEdit(app_, "Change stop opacity", kStopOpacity));
  EXPECT_TRUE(popup_.beginContinuousEdit(app_, "Change gradient angle", kAngle));
  EXPECT_TRUE(popup_.continuousEditOpen());
  popup_.endContinuousEdit(app_);
}

// The blocked control edits again once it is no longer held, even if its release went unseen.
TEST_F(PaintPopupControllerTest, ADroppedContinuousEditUnblocksWhenItsControlIsReleased) {
  load(Document(R"svg(<defs><linearGradient id="g1">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient><linearGradient id="g2">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g1)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g2)"/>)svg"));
  select({"a"});
  constexpr std::uint32_t kAngle = 9;
  EXPECT_TRUE(popup_.beginContinuousEdit(app_, "Change gradient angle", kAngle));
  select({"b"});
  popup_.releaseDroppedControl(kAngle);
  EXPECT_FALSE(popup_.beginContinuousEdit(app_, "Change gradient angle", kAngle));
  popup_.releaseDroppedControl(0);
  EXPECT_FALSE(popup_.continuousEditDropped());
  EXPECT_TRUE(popup_.beginContinuousEdit(app_, "Change gradient angle", kAngle));
  popup_.endContinuousEdit(app_);
}

// With rules the users query cannot see, a local copy is refused, so the popup does not offer it.
TEST_F(PaintPopupControllerTest, ImportedRulesOfferNoLocalCopy) {
  load(Document(R"svg(<style>@import url("data:text/css,.p%7Bfill:url(%23g)%7D");</style>)svg"
                R"svg(<defs><linearGradient id="g">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  ASSERT_EQ(popup_.kind(), PaintKind::ReadOnly);
  EXPECT_EQ(popup_.readOnlyAction(), PaintReadOnlyAction::None);
}

}  // namespace
}  // namespace donner::editor
