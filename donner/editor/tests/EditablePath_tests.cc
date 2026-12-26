#include "donner/editor/EditablePath.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "donner/base/BezierUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/parser/PathParser.h"

namespace donner::editor {
namespace {

using ::testing::DoubleNear;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::Optional;
using ::testing::SizeIs;

MATCHER_P(CoincidesWith, expected, "anchor coincident with " + testing::PrintToString(expected)) {
  return arg.isCoincidentWith(expected);
}

MATCHER_P2(SegmentHitIs, from, t,
           "segment hit from " + testing::PrintToString(from) +
               " at t=" + testing::PrintToString(t)) {
  *result_listener << "actual from=" << arg.from << " t=" << arg.t;
  return arg.from == from && std::abs(arg.t - t) <= 1e-6;
}

EditableAnchor Corner(double x, double y) {
  return EditableAnchor{.point = Vector2d(x, y)};
}

EditableAnchor WithHandles(Vector2d point, std::optional<Vector2d> in,
                           std::optional<Vector2d> out) {
  return EditableAnchor{.point = point, .inHandle = in, .outHandle = out};
}

/// Parses \p pathData into \p out, failing the test fatally when it does not parse. Call through
/// ASSERT_NO_FATAL_FAILURE so the test stops before using \p out.
void ParseInto(std::string_view pathData, EditablePath& out) {
  std::optional<EditablePath> path = EditablePath::Parse(pathData);
  ASSERT_THAT(path, Optional(::testing::_)) << "failed to parse: " << pathData;
  out = std::move(*path);
}

/// \p pathData parsed and serialized again, or a marker string when it does not parse.
std::string RoundTrip(std::string_view pathData) {
  const std::optional<EditablePath> path = EditablePath::Parse(pathData);
  return path.has_value() ? path->toPathData() : "<parse failure>";
}

EditablePathHitParams Identity(double pixelsPerDocUnit = 1.0, double tolerancePixels = 6.0) {
  return EditablePathHitParams{.documentFromLocal = Transform2d(),
                               .pixelsPerDocUnit = pixelsPerDocUnit,
                               .tolerancePixels = tolerancePixels};
}

constexpr EditableAnchorRef Ref(std::size_t subpath, std::size_t anchor) {
  return EditableAnchorRef{.subpath = subpath, .anchor = anchor};
}

// --- Parse and serialize ---------------------------------------------------------------------

TEST(EditablePathTest, RoundTripsLinesCubicsAndCloses) {
  for (const std::string_view pathData : {
           "M 10 20",
           "M 10 20 L 30 40 C 1 2 3 4 5 6",
           "M 0 0 L 10 0 L 10 10 Z",
           "M 0 0 L 10 0 C 20 0 0 20 0 0 Z",
           "M 0.5 -1.25 C 3 4 5 6 7 8 L 9 10",
       }) {
    EXPECT_THAT(RoundTrip(pathData), Eq(pathData));
  }
}

TEST(EditablePathTest, CurvedCloseMergesIntoFirstAnchor) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 10 0 C 20 0 0 20 0 0 Z", path));

  ASSERT_THAT(path.subpaths(), SizeIs(1));
  EXPECT_THAT(path.subpaths()[0], Field("closed", &EditableSubpath::closed, true));
  EXPECT_THAT(
      path.subpaths()[0].anchors,
      ElementsAre(CoincidesWith(WithHandles(Vector2d(0, 0), Vector2d(0, 20), std::nullopt)),
                  CoincidesWith(WithHandles(Vector2d(10, 0), std::nullopt, Vector2d(20, 0)))));
}

TEST(EditablePathTest, SingleSegmentLoopKeepsItsCurve) {
  constexpr std::string_view kPathData = "M 0 0 C 10 0 10 10 0 0 Z";
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto(kPathData, path));

  ASSERT_THAT(path.subpaths(), SizeIs(1));
  EXPECT_THAT(path.subpaths()[0].anchors, SizeIs(2));
  EXPECT_THAT(path.toPathData(), Eq(kPathData));
}

TEST(EditablePathTest, ExplicitStraightCloseFoldsIntoZ) {
  EXPECT_THAT(RoundTrip("M 0 0 L 10 0 L 10 10 L 0 0 Z"), Eq("M 0 0 L 10 0 L 10 10 Z"));
}

TEST(EditablePathTest, ParsesMultipleSubpaths) {
  constexpr std::string_view kPathData = "M 0 0 L 10 0 L 10 10 Z M 20 20 C 25 20 30 25 30 30";
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto(kPathData, path));

  ASSERT_THAT(path.subpaths(), SizeIs(2));
  EXPECT_THAT(path.subpaths()[0], Field("closed", &EditableSubpath::closed, true));
  EXPECT_THAT(path.subpaths()[0].anchors, SizeIs(3));
  EXPECT_THAT(path.subpaths()[1], Field("closed", &EditableSubpath::closed, false));
  EXPECT_THAT(
      path.subpaths()[1].anchors,
      ElementsAre(CoincidesWith(WithHandles(Vector2d(20, 20), std::nullopt, Vector2d(25, 20))),
                  CoincidesWith(WithHandles(Vector2d(30, 30), Vector2d(30, 25), std::nullopt))));
  EXPECT_THAT(path.toPathData(), Eq(kPathData));
}

TEST(EditablePathTest, RoundTripsOpenAndClosedSubpathsOfLinesAndCubics) {
  for (const std::string_view pathData : {
           "M 0 0 L 10 0 L 10 10 Z M 20 20 L 30 20",
           "M 0 0 C 1 2 3 4 5 6 M 10 10 L 20 10 L 20 20 Z M 40 40 C 41 42 43 44 45 46 Z",
           "M 0 0 L 10 0 Z M 0 0 L 0 10 Z",
       }) {
    EXPECT_THAT(RoundTrip(pathData), Eq(pathData));
  }
}

TEST(EditablePathTest, UneditedCompoundDataRoundTripsByteForByte) {
  for (const std::string_view pathData : {
           "M0,0 L10,0 10,10Z M 30 30 l 10 0 l 0 10 z",
           "  M 0 0 h 10 v 10 z m 20 20 q 5 5 10 0",
           "M 0 0 A 10 10 0 0 1 20 0\nM 50 50 L 60 60",
       }) {
    EXPECT_THAT(RoundTrip(pathData), Eq(pathData));
  }
}

TEST(EditablePathTest, EditingMinifiedDataAddsNoBytesBetweenUneditedSubpaths) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M0 0L1 1zM2 2L3 3zM5 5L6 6", path));

  path.anchor(Ref(0, 1)).point = Vector2d(4, 1);

  EXPECT_THAT(path.toPathData(), Eq("M 0 0 L 4 1 Z M2 2L3 3zM5 5L6 6"));
}

TEST(EditablePathTest, EditingAnEarlierSubpathKeepsTrailingWhitespaceOfTheLast) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 1 1\nM 2 2 L 3 3\n", path));

  path.anchor(Ref(0, 1)).point = Vector2d(4, 1);

  EXPECT_THAT(path.toPathData(), Eq("M 0 0 L 4 1 M 2 2 L 3 3\n"));
}

TEST(EditablePathTest, EditingOneSubpathKeepsTheOthersAsAuthored) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(
      ParseInto("M 0 0 A 10 10 0 0 1 20 0 M 30 30 l 10 0 l 0 10 z M50,50 H60", path));

  path.anchor(Ref(1, 1)).point = Vector2d(44, 30);

  EXPECT_THAT(path.toPathData(),
              Eq("M 0 0 A 10 10 0 0 1 20 0 M 30 30 L 44 30 L 40 40 Z M50,50 H60"));
}

TEST(EditablePathTest, RelativeMoveToAfterAClosedSubpathFollowsItsStart) {
  // After `Z` the current point is the subpath's start, so moving its last anchor leaves the
  // relative moveto after it resolving to the same place.
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 10 0 L 10 10 Z m 20 0 l 5 0", path));

  path.anchor(Ref(0, 2)).point = Vector2d(12, 12);
  EXPECT_THAT(path.toPathData(), Eq("M 0 0 L 10 0 L 12 12 Z m 20 0 l 5 0"));

  path.anchor(Ref(0, 0)).point = Vector2d(1, 0);
  EXPECT_THAT(path.toPathData(), Eq("M 1 0 L 10 0 L 12 12 Z M 20 0 L 25 0"));
}

TEST(EditablePathTest, MovedEndPointRewritesARelativeMoveToAfterIt) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 10 0 m 20 0 l 5 0 M 50 50 l 1 1", path));

  path.anchor(Ref(0, 1)).point = Vector2d(12, 0);

  // The relative moveto was measured from (10, 0), so its subpath is written in absolute form;
  // the absolute moveto after it does not depend on the edit and keeps its text.
  EXPECT_THAT(path.toPathData(), Eq("M 0 0 L 12 0 M 30 0 L 35 0 M 50 50 l 1 1"));
}

TEST(EditablePathTest, RemovingASubpathRewritesARelativeMoveToAfterIt) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 10 0 M 5 5 L 6 6 m 20 0 l 5 0", path));
  ASSERT_THAT(path.subpaths(), SizeIs(3));

  ASSERT_THAT(path.removeAnchor(Ref(1, 1)), Eq(true));
  ASSERT_THAT(path.removeAnchor(Ref(1, 0)), Eq(true));
  ASSERT_THAT(path.subpaths(), SizeIs(2));

  EXPECT_THAT(path.toPathData(), Eq("M 0 0 L 10 0 M 26 6 L 31 6"));
}

TEST(EditablePathTest, ImplicitSubpathAfterCloseSerializesCanonically) {
  // Drawing after `Z` without a moveto starts a subpath with no text of its own, so the data is
  // written in canonical form rather than split by guesswork. No moveto is added for it.
  EXPECT_THAT(RoundTrip("M 10 10 L 20 10 L 20 20 Z L 0 0 M 5 5 l 1 0"),
              Eq("M 10 10 L 20 10 L 20 20 Z L 0 0 M 5 5 L 6 5"));
}

// An added moveto would be one more vertex, with one more marker on it.
TEST(EditablePathTest, EditingAnAnchorKeepsTheNumberOfVerticesAfterClose) {
  for (const std::string_view pathData : {
           "M50 50 H150 V150 Z L50 150",
           "M50 50 H150 V150 Z L50 150 Z",
           "M50 50 H150 V150 Z C30 80 30 120 50 150",
           "M50 50 H150 V150 Z M50 50 L50 150",
       }) {
    SCOPED_TRACE(pathData);
    EditablePath path;
    ASSERT_NO_FATAL_FAILURE(ParseInto(pathData, path));
    path.anchor(Ref(0, 1)).point = Vector2d(160, 50);
    path.anchor(Ref(1, 1)).point = Vector2d(50, 160);

    const ParseResult<Path> before = svg::parser::PathParser::Parse(pathData);
    ASSERT_THAT(before, NoParseError());
    const ParseResult<Path> after = svg::parser::PathParser::Parse(path.toPathData());
    ASSERT_THAT(after, NoParseError());
    EXPECT_THAT(after.result().vertices(), SizeIs(before.result().vertices().size()));
  }
}

TEST(EditablePathTest, ArcToItsOwnStartAfterCloseAddsNothing) {
  EXPECT_THAT(RoundTrip("M 50 50 L 150 50 L 150 150 Z A 10 10 0 0 1 50 50"),
              Eq("M 50 50 L 150 50 L 150 150 Z"));
}

TEST(EditablePathTest, SubpathAfterCloseGetsAMoveToOnlyWhenItNeedsOne) {
  const auto edited = [](auto&& edit) {
    EditablePath path;
    ParseInto("M 0 0 L 10 0 L 10 10 Z L 0 20 L 5 20", path);
    edit(path);
    return path.toPathData();
  };

  EXPECT_THAT(edited([](EditablePath& path) { path.anchor(Ref(0, 1)).point = Vector2d(12, 0); }),
              Eq("M 0 0 L 12 0 L 10 10 Z L 0 20 L 5 20"));
  // The two subpaths no longer start at the same point.
  EXPECT_THAT(edited([](EditablePath& path) { path.anchor(Ref(0, 0)).point = Vector2d(1, 0); }),
              Eq("M 1 0 L 10 0 L 10 10 Z M 0 0 L 0 20 L 5 20"));
  EXPECT_THAT(edited([](EditablePath& path) { path.removeAnchor(Ref(1, 0)); }),
              Eq("M 0 0 L 10 0 L 10 10 Z M 0 20 L 5 20"));
  // The first subpath no longer ends at its start.
  EXPECT_THAT(edited([](EditablePath& path) { path.subpaths()[0].closed = false; }),
              Eq("M 0 0 L 10 0 L 10 10 M 0 0 L 0 20 L 5 20"));
  EXPECT_THAT(edited([](EditablePath& path) { path.subpaths().erase(path.subpaths().begin()); }),
              Eq("M 0 0 L 0 20 L 5 20"));
  // A subpath of one point has nothing but its moveto.
  EXPECT_THAT(edited([](EditablePath& path) {
                path.removeAnchor(Ref(1, 2));
                path.removeAnchor(Ref(1, 1));
              }),
              Eq("M 0 0 L 10 0 L 10 10 Z M 0 0"));
}

TEST(EditablePathTest, DrawingAfterCloseStartsSubpathAtCloseStart) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 10 10 L 20 10 L 20 20 Z L 0 0", path));

  ASSERT_THAT(path.subpaths(), SizeIs(2));
  EXPECT_THAT(path.subpaths()[1].anchors,
              ElementsAre(CoincidesWith(Corner(10, 10)), CoincidesWith(Corner(0, 0))));
}

TEST(EditablePathTest, QuadraticBecomesExactCubic) {
  EXPECT_THAT(RoundTrip("M 0 0 Q 30 30 60 0"), Eq("M 0 0 C 20 20 40 20 60 0"));
}

TEST(EditablePathTest, ArcBecomesCubicsEndingAtArcEnd) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 A 10 10 0 0 1 20 0", path));

  ASSERT_THAT(path.subpaths(), SizeIs(1));
  const std::vector<EditableAnchor>& anchors = path.subpaths()[0].anchors;
  ASSERT_THAT(anchors.size(), ::testing::Ge(2u));
  EXPECT_THAT(anchors.back().point.distance(Vector2d(20, 0)), DoubleNear(0.0, 1e-9));
  for (std::size_t i = 1; i < anchors.size(); ++i) {
    EXPECT_TRUE(EditablePath::IsCubicSegment(anchors[i - 1u], anchors[i])) << "segment " << i;
  }
  // The converted form is stable: it re-parses to the same path data.
  EXPECT_THAT(RoundTrip(path.toPathData()), Eq(path.toPathData()));
}

TEST(EditablePathTest, RejectsUnparseableOrEmptyData) {
  EXPECT_THAT(EditablePath::Parse(""), Eq(std::nullopt));
  EXPECT_THAT(EditablePath::Parse("M"), Eq(std::nullopt));
  EXPECT_THAT(EditablePath::Parse("M 0 0 L 10"), Eq(std::nullopt));
  EXPECT_THAT(EditablePath::FromPath(Path()), Eq(std::nullopt));
}

// --- Anchor notions ----------------------------------------------------------------------------

TEST(EditablePathTest, SmoothNeedsOppositeCollinearHandles) {
  const Vector2d point(10, 10);
  EXPECT_TRUE(WithHandles(point, Vector2d(0, 10), Vector2d(30, 10)).isSmooth());
  EXPECT_FALSE(WithHandles(point, Vector2d(0, 10), Vector2d(10, 30)).isSmooth());
  EXPECT_FALSE(WithHandles(point, std::nullopt, Vector2d(30, 10)).isSmooth());
  EXPECT_FALSE(Corner(10, 10).hasHandles());

  const EditableAnchor coincident = WithHandles(point, point, point);
  EXPECT_FALSE(coincident.hasInHandle());
  EXPECT_FALSE(coincident.hasOutHandle());
  EXPECT_FALSE(coincident.isSmooth());
}

// --- Hit testing -------------------------------------------------------------------------------

TEST(EditablePathTest, PointHitToleranceIsInScreenPixels) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 10 10 L 50 10", path));

  // At 2 pixels per unit, 6 pixels is 3 document units.
  EXPECT_THAT(path.hitTestPoints(Vector2d(12.9, 10), Identity(2.0)),
              Optional(Eq(EditablePointHit{.anchor = Ref(0, 0)})));
  EXPECT_THAT(path.hitTestPoints(Vector2d(13.1, 10), Identity(2.0)), Eq(std::nullopt));
  EXPECT_THAT(path.hitTestPoints(Vector2d(13.1, 10), Identity(1.0)),
              Optional(Eq(EditablePointHit{.anchor = Ref(0, 0)})));
}

TEST(EditablePathTest, HandleTakesHitOnlyWhenStrictlyCloser) {
  EditablePath path({EditableSubpath{
      .anchors = {WithHandles(Vector2d(10, 10), std::nullopt, Vector2d(14, 10)), Corner(50, 10)}}});

  EXPECT_THAT(
      path.hitTestPoints(Vector2d(12, 10), Identity()),
      Optional(Eq(EditablePointHit{.anchor = Ref(0, 0), .part = EditablePathPart::Anchor})));
  EXPECT_THAT(
      path.hitTestPoints(Vector2d(12.5, 10), Identity()),
      Optional(Eq(EditablePointHit{.anchor = Ref(0, 0), .part = EditablePathPart::OutHandle})));
}

TEST(EditablePathTest, LastAnchorWinsEquallyCloseTie) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 10 0", path));

  EXPECT_THAT(path.hitTestPoints(Vector2d(5, 0), Identity()),
              Optional(Eq(EditablePointHit{.anchor = Ref(0, 1)})));
}

TEST(EditablePathTest, FirstSegmentWinsEquallyCloseTie) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 10 0 L 0 0", path));

  EXPECT_THAT(path.hitTestSegments(Vector2d(5, 1), Identity()),
              Optional(SegmentHitIs(Ref(0, 0), 0.5)));
}

TEST(EditablePathTest, CoincidentHandlesAreNotHitTargets) {
  const Vector2d point(10, 10);
  EditablePath path({EditableSubpath{.anchors = {WithHandles(point, point, point)}}});

  EXPECT_THAT(path.hitTestPoints(Vector2d(11, 10), Identity()),
              Optional(Eq(EditablePointHit{.anchor = Ref(0, 0)})));
}

TEST(EditablePathTest, PointHitAddressesSubpath) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 10 0 M 100 100 L 110 100", path));

  EXPECT_THAT(path.hitTestPoints(Vector2d(109, 100), Identity()),
              Optional(Eq(EditablePointHit{.anchor = Ref(1, 1)})));
}

TEST(EditablePathTest, HitTestsMapLocalGeometryThroughTransform) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 10 10 L 30 10", path));
  const EditablePathHitParams params{
      .documentFromLocal = Transform2d::Scale(2.0) * Transform2d::Translate(100.0, 0.0),
      .pixelsPerDocUnit = 1.0,
      .tolerancePixels = 6.0};

  // Local (10, 10) and (30, 10) land at document (120, 20) and (160, 20).
  EXPECT_THAT(path.hitTestPoints(Vector2d(121, 20), params),
              Optional(Eq(EditablePointHit{.anchor = Ref(0, 0)})));
  EXPECT_THAT(path.hitTestPoints(Vector2d(10, 10), params), Eq(std::nullopt));
  EXPECT_THAT(path.hitTestSegments(Vector2d(130, 22), params),
              Optional(SegmentHitIs(Ref(0, 0), 0.25)));
  EXPECT_THAT(path.hitTestSegments(Vector2d(15, 10), params), Eq(std::nullopt));
}

TEST(EditablePathTest, SegmentHitIncludesClosingSegment) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 40 0 L 40 40 L 0 40 Z", path));

  EXPECT_THAT(path.hitTestSegments(Vector2d(1, 30), Identity()),
              Optional(SegmentHitIs(Ref(0, 3), 0.25)));
  EditablePath open;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 40 0 L 40 40 L 0 40", open));
  EXPECT_THAT(open.hitTestSegments(Vector2d(1, 30), Identity()), Eq(std::nullopt));
}

TEST(EditablePathTest, SegmentHitFindsCubicParameter) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 C 0 40 80 40 80 0", path));

  // The curve passes through (40, 30) at t = 0.5.
  EXPECT_THAT(path.hitTestSegments(Vector2d(40, 32), Identity()),
              Optional(SegmentHitIs(Ref(0, 0), 0.5)));
}

TEST(EditablePathTest, DegenerateStraightSegmentIsNeverHit) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 10 10 L 10 10", path));

  EXPECT_THAT(path.hitTestSegments(Vector2d(10, 10), Identity()), Eq(std::nullopt));
}

// --- Edits -------------------------------------------------------------------------------------

TEST(EditablePathTest, InsertOnLineAddsCorner) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 10 10 L 90 10", path));

  EXPECT_THAT(path.insertAnchor(EditableSegmentHit{.from = Ref(0, 0), .t = 0.5}), Eq(Ref(0, 1)));
  EXPECT_THAT(path.toPathData(), Eq("M 10 10 L 50 10 L 90 10"));
}

TEST(EditablePathTest, InsertOnCubicPreservesShape) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 C 0 40 80 40 80 0", path));

  EXPECT_THAT(path.insertAnchor(EditableSegmentHit{.from = Ref(0, 0), .t = 0.5}), Eq(Ref(0, 1)));
  EXPECT_THAT(path.toPathData(), Eq("M 0 0 C 0 20 20 30 40 30 C 60 30 80 20 80 0"));
}

TEST(EditablePathTest, InsertOnCubicAtUnevenParameterTracesOriginalCurve) {
  const Vector2d p0(0, 0);
  const Vector2d p1(10, 60);
  const Vector2d p2(70, -20);
  const Vector2d p3(90, 30);
  EditablePath path({EditableSubpath{
      .anchors = {WithHandles(p0, std::nullopt, p1), WithHandles(p3, p2, std::nullopt)}}});
  constexpr double kSplitT = 0.3;
  path.insertAnchor(EditableSegmentHit{.from = Ref(0, 0), .t = kSplitT});

  const std::vector<EditableAnchor>& anchors = path.subpaths()[0].anchors;
  ASSERT_THAT(anchors, SizeIs(3));
  for (const double s : {0.0, 0.25, 0.6, 1.0}) {
    const Vector2d left = EvalCubic(anchors[0].point, *anchors[0].outHandle, *anchors[1].inHandle,
                                    anchors[1].point, s);
    const Vector2d right = EvalCubic(anchors[1].point, *anchors[1].outHandle, *anchors[2].inHandle,
                                     anchors[2].point, s);
    EXPECT_THAT(left.distance(EvalCubic(p0, p1, p2, p3, s * kSplitT)), DoubleNear(0.0, 1e-9));
    EXPECT_THAT(right.distance(EvalCubic(p0, p1, p2, p3, kSplitT + s * (1.0 - kSplitT))),
                DoubleNear(0.0, 1e-9));
  }
}

TEST(EditablePathTest, InsertOnClosingSegmentAppendsAnchor) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 40 0 L 40 40 Z", path));

  EXPECT_THAT(path.insertAnchor(EditableSegmentHit{.from = Ref(0, 2), .t = 0.5}), Eq(Ref(0, 3)));
  EXPECT_THAT(path.toPathData(), Eq("M 0 0 L 40 0 L 40 40 L 20 20 Z"));
}

TEST(EditablePathTest, InsertInSecondSubpathLeavesFirstAlone) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 10 0 M 0 10 L 10 10", path));

  EXPECT_THAT(path.insertAnchor(EditableSegmentHit{.from = Ref(1, 0), .t = 0.5}), Eq(Ref(1, 1)));
  EXPECT_THAT(path.toPathData(), Eq("M 0 0 L 10 0 M 0 10 L 5 10 L 10 10"));
}

TEST(EditablePathTest, RemoveReconnectsNeighborsThroughTheirHandles) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 C 0 10 10 20 20 20 C 30 20 40 10 40 0", path));

  EXPECT_TRUE(path.removeAnchor(Ref(0, 1)));
  EXPECT_THAT(path.toPathData(), Eq("M 0 0 C 0 10 40 10 40 0"));
}

TEST(EditablePathTest, RemoveEndAnchorShortensOpenSubpath) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 10 0 L 20 0", path));

  EXPECT_TRUE(path.removeAnchor(Ref(0, 2)));
  EXPECT_THAT(path.toPathData(), Eq("M 0 0 L 10 0"));
  EXPECT_TRUE(path.removeAnchor(Ref(0, 0)));
  EXPECT_THAT(path.toPathData(), Eq("M 10 0"));
}

TEST(EditablePathTest, RemoveFirstAnchorOfClosedSubpathStaysClosed) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 40 0 L 40 40 L 0 40 Z", path));

  EXPECT_TRUE(path.removeAnchor(Ref(0, 0)));
  EXPECT_THAT(path.toPathData(), Eq("M 40 0 L 40 40 L 0 40 Z"));
}

TEST(EditablePathTest, RemovingLastAnchorOfSubpathRemovesSubpath) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 10 0 M 50 50", path));

  EXPECT_TRUE(path.removeAnchor(Ref(1, 0)));
  EXPECT_THAT(path.subpaths(), SizeIs(1));
  EXPECT_THAT(path.toPathData(), Eq("M 0 0 L 10 0"));
  EXPECT_FALSE(path.removeAnchor(Ref(1, 0)));
  EXPECT_FALSE(path.removeAnchor(Ref(0, 2)));
}

TEST(EditablePathTest, ConvertToCornerDropsHandles) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 C 0 10 10 20 20 20 C 30 20 40 10 40 0", path));

  EXPECT_TRUE(path.convertToCorner(Ref(0, 1)));
  EXPECT_THAT(path.toPathData(), Eq("M 0 0 C 0 10 20 20 20 20 C 20 20 40 10 40 0"));
  EXPECT_FALSE(path.convertToCorner(Ref(0, 1)));
}

TEST(EditablePathTest, ConvertToSmoothAlignsHandlesWithNeighborChord) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 30 0 L 60 30", path));

  EXPECT_TRUE(path.convertToSmooth(Ref(0, 1)));
  const EditableAnchor& anchor = path.anchor(Ref(0, 1));
  const Vector2d direction = Vector2d(60, 30).normalize();
  EXPECT_THAT(anchor,
              CoincidesWith(WithHandles(Vector2d(30, 0), Vector2d(30, 0) - direction * 10.0,
                                        Vector2d(30, 0) + direction * (std::sqrt(1800.0) / 3.0))));
  EXPECT_TRUE(anchor.isSmooth());
  EXPECT_FALSE(path.convertToSmooth(Ref(0, 1)));
}

TEST(EditablePathTest, ConvertToSmoothGivesOpenEndOneHandleAndWrapsClosed) {
  EditablePath open;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 30 0", open));
  EXPECT_TRUE(open.convertToSmooth(Ref(0, 0)));
  EXPECT_THAT(open.anchor(Ref(0, 0)),
              CoincidesWith(WithHandles(Vector2d(0, 0), std::nullopt, Vector2d(10, 0))));
  EXPECT_FALSE(open.convertToSmooth(Ref(0, 0)));

  EditablePath closed;

  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 30 0 L 0 30 Z", closed));
  EXPECT_TRUE(closed.convertToSmooth(Ref(0, 0)));
  EXPECT_TRUE(closed.anchor(Ref(0, 0)).isSmooth());
}

TEST(EditablePathTest, ConvertToSmoothNeedsADirection) {
  EditablePath single;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 5 5", single));
  EXPECT_FALSE(single.convertToSmooth(Ref(0, 0)));

  EditablePath folded;

  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 L 10 0 L 0 0", folded));
  EXPECT_FALSE(folded.convertToSmooth(Ref(0, 1)));
}

TEST(EditablePathTest, MoveAnchorCarriesHandlesFromStartWithoutDrift) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M 0 0 C 10 0 20 10 30 10", path));
  const EditableAnchor start = path.anchor(Ref(0, 1));

  EXPECT_TRUE(path.moveAnchor(Ref(0, 1), start, Vector2d(5, 5)));
  EXPECT_TRUE(path.moveAnchor(Ref(0, 1), start, Vector2d(2, -1)));
  EXPECT_THAT(path.anchor(Ref(0, 1)),
              CoincidesWith(WithHandles(Vector2d(32, 9), Vector2d(22, 9), std::nullopt)));
  EXPECT_FALSE(path.moveAnchor(Ref(0, 1), start, Vector2d(2, -1)));
}

TEST(EditablePathTest, MoveHandleWithoutCouplingLeavesOppositeHandle) {
  EditablePath path({EditableSubpath{
      .anchors = {WithHandles(Vector2d(10, 10), Vector2d(0, 10), Vector2d(20, 10))}}});

  EXPECT_TRUE(path.moveHandle(Ref(0, 0), EditableHandleSide::Out, Vector2d(10, 25), std::nullopt));
  EXPECT_THAT(path.anchor(Ref(0, 0)),
              CoincidesWith(WithHandles(Vector2d(10, 10), Vector2d(0, 10), Vector2d(10, 25))));
}

TEST(EditablePathTest, MoveHandleWithCouplingKeepsOppositeCollinear) {
  EditablePath path({EditableSubpath{
      .anchors = {WithHandles(Vector2d(10, 10), Vector2d(0, 10), Vector2d(20, 10))}}});

  EXPECT_TRUE(path.moveHandle(Ref(0, 0), EditableHandleSide::In, Vector2d(10, 30), 7.0));
  EXPECT_THAT(path.anchor(Ref(0, 0)),
              CoincidesWith(WithHandles(Vector2d(10, 10), Vector2d(10, 30), Vector2d(10, 3))));
  EXPECT_FALSE(path.moveHandle(Ref(0, 0), EditableHandleSide::In, Vector2d(10, 30), 7.0));
}

TEST(EditablePathTest, MoveHandleOntoAnchorDoesNotTurnOpposite) {
  EditablePath path({EditableSubpath{
      .anchors = {WithHandles(Vector2d(10, 10), Vector2d(0, 10), Vector2d(20, 10))}}});

  EXPECT_TRUE(path.moveHandle(Ref(0, 0), EditableHandleSide::Out, Vector2d(10, 10), 10.0));
  EXPECT_THAT(path.anchor(Ref(0, 0)),
              CoincidesWith(WithHandles(Vector2d(10, 10), Vector2d(0, 10), Vector2d(10, 10))));
}

TEST(EditablePathTest, RepeatedClosePathsRoundTripAndSurviveEdits) {
  EditablePath path;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M0 0 L30 0 Z Z", path));
  ASSERT_THAT(path.subpaths(), SizeIs(1));
  EXPECT_THAT(path.subpaths()[0], Field("closed", &EditableSubpath::closed, true));
  EXPECT_THAT(path.subpaths()[0],
              Field("repeatedCloses", &EditableSubpath::repeatedCloses, uint16_t{1}));
  EXPECT_THAT(path.toPathData(), Eq("M 0 0 L 30 0 Z Z"));

  const EditableAnchor start = path.anchor(Ref(0, 1));
  EXPECT_TRUE(path.moveAnchor(Ref(0, 1), start, Vector2d(10, 0)));
  EXPECT_THAT(path.toPathData(), Eq("M 0 0 L 40 0 Z Z"));

  EditablePath compound;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M0 0 L30 0 Z Z M50 0 L60 0", compound));
  ASSERT_THAT(compound.subpaths(), SizeIs(2));
  EXPECT_THAT(compound.subpaths()[0],
              Field("repeatedCloses", &EditableSubpath::repeatedCloses, uint16_t{1}));
  const EditableAnchor firstEnd = compound.anchor(Ref(0, 1));
  EXPECT_TRUE(compound.moveAnchor(Ref(0, 1), firstEnd, Vector2d(5, 0)));
  EXPECT_THAT(compound.toPathData(), Eq("M 0 0 L 35 0 Z Z M50 0 L60 0"));

  // Editing repeatedCloses directly invalidates source reuse for an unedited compound subpath.
  EditablePath editedRepeats;
  ASSERT_NO_FATAL_FAILURE(ParseInto("M0 0 L30 0 Z Z M50 0 L60 0", editedRepeats));
  editedRepeats.subpaths()[0].repeatedCloses = 2;
  EXPECT_THAT(editedRepeats.toPathData(), Eq("M 0 0 L 30 0 Z Z Z M50 0 L60 0"));
}

}  // namespace
}  // namespace donner::editor
