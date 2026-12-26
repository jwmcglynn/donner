#include "donner/editor/EditablePath.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "donner/base/BezierUtils.h"
#include "donner/base/FormatNumber.h"
#include "donner/base/Utils.h"
#include "donner/svg/parser/PathParser.h"

namespace donner::editor {

namespace {

/// Squared length below which a straight segment is degenerate and never hit.
constexpr double kDegenerateSegmentLengthSquared = 1e-12;

/// Whether two optional points are both absent or both present and coincident.
bool AreCoincidentOptional(const std::optional<Vector2d>& lhs, const std::optional<Vector2d>& rhs) {
  if (lhs.has_value() != rhs.has_value()) {
    return false;
  }
  return !lhs.has_value() || AreCoincident(*lhs, *rhs);
}

/// \p point moved by \p delta, or nullopt when \p point is absent.
std::optional<Vector2d> Translated(const std::optional<Vector2d>& point, const Vector2d& delta) {
  return point.has_value() ? std::make_optional(*point + delta) : std::nullopt;
}

/// The other handle of the same anchor.
EditableHandleSide Opposite(EditableHandleSide side) {
  return side == EditableHandleSide::In ? EditableHandleSide::Out : EditableHandleSide::In;
}

/// Formats a point as `x y` with shortest round-trip numbers.
std::string FormatPoint(const Vector2d& point) {
  return donner::detail::FormatNumberForSVG(point.x) + " " +
         donner::detail::FormatNumberForSVG(point.y);
}

/// Appends the segment from \p from to \p to as ` L x y` or ` C x1 y1 x2 y2 x y`.
void AppendSegmentData(const EditableAnchor& from, const EditableAnchor& to, std::string& out) {
  if (!EditablePath::IsCubicSegment(from, to)) {
    out += " L " + FormatPoint(to.point);
    return;
  }
  out += " C " + FormatPoint(from.outHandle.value_or(from.point)) + " " +
         FormatPoint(to.inHandle.value_or(to.point)) + " " + FormatPoint(to.point);
}

/// Appends one subpath as `M ...`, unless \p writeMoveTo is false, followed by its segments and a
/// closing `Z` when closed.
void AppendSubpathData(const EditableSubpath& subpath, bool writeMoveTo, std::string& out) {
  const std::vector<EditableAnchor>& anchors = subpath.anchors;
  if (writeMoveTo) {
    out += "M " + FormatPoint(anchors.front().point);
  }
  for (std::size_t i = 1; i < anchors.size(); ++i) {
    AppendSegmentData(anchors[i - 1u], anchors[i], out);
  }

  if (subpath.closed) {
    // `Z` closes with a straight line, so a curved close needs its cubic written explicitly.
    if (anchors.size() > 1u && EditablePath::IsCubicSegment(anchors.back(), anchors.front())) {
      AppendSegmentData(anchors.back(), anchors.front(), out);
    }
    out += " Z";
    for (uint16_t i = 0; i < subpath.repeatedCloses; ++i) {
      out += " Z";
    }
  }
}

/// Applies one drawing command to the last subpath. Returns false when there is no subpath to
/// extend.
bool AppendDrawCommand(const Path& path, const Path::Command& command,
                       std::vector<EditableSubpath>& subpaths) {
  if (subpaths.empty()) {
    return false;
  }

  EditableSubpath& subpath = subpaths.back();
  std::vector<EditableAnchor>& anchors = subpath.anchors;
  const std::span<const Vector2d> points = path.points().subspan(command.pointIndex);
  switch (command.verb) {
    case Path::Verb::MoveTo: break;
    case Path::Verb::LineTo: anchors.push_back(EditableAnchor{.point = points[0]}); break;
    case Path::Verb::QuadTo: {
      // Degree elevation: the cubic with these handles traces the quadratic exactly.
      const Vector2d start = anchors.back().point;
      const Vector2d control = points[0];
      const Vector2d end = points[1];
      anchors.back().outHandle = start + (control - start) * (2.0 / 3.0);
      anchors.push_back(
          EditableAnchor{.point = end, .inHandle = end + (control - end) * (2.0 / 3.0)});
      break;
    }
    case Path::Verb::CurveTo:
      anchors.back().outHandle = points[0];
      anchors.push_back(EditableAnchor{.point = points[2], .inHandle = points[1]});
      break;
    case Path::Verb::ClosePath:
      subpath.closed = true;
      subpath.repeatedCloses = command.repeatedCloses;
      break;
  }
  return true;
}

/// A curved close serializes as a cubic ending on the first anchor followed by `Z`, which parses
/// as a duplicate last anchor. Fold it back into the first anchor's incoming handle, unless that
/// would leave a single anchor and drop a one-segment loop.
void MergeClosingDuplicate(EditableSubpath& subpath) {
  std::vector<EditableAnchor>& anchors = subpath.anchors;
  if (subpath.closed && anchors.size() > 2u &&
      AreCoincident(anchors.front().point, anchors.back().point)) {
    anchors.front().inHandle = anchors.back().inHandle;
    anchors.pop_back();
  }
}

/// The current point after drawing \p subpath: its start when closed, otherwise its last anchor.
Vector2d SubpathEndPoint(const EditableSubpath& subpath) {
  return subpath.closed ? subpath.anchors.front().point : subpath.anchors.back().point;
}

/// \p subpath alone in canonical path data. Without the moveto, the data starts with a space.
std::string CanonicalSubpathData(const EditableSubpath& subpath, bool writeMoveTo) {
  std::string data;
  AppendSubpathData(subpath, writeMoveTo, data);
  return data;
}

/// Whether \p lhs and \p rhs are exactly the same point.
bool SamePoint(const Vector2d& lhs, const Vector2d& rhs) {
  return lhs.x == rhs.x && lhs.y == rhs.y;
}

/// Whether \p lhs and \p rhs hold exactly the same point or are both absent.
bool SameOptionalPoint(const std::optional<Vector2d>& lhs, const std::optional<Vector2d>& rhs) {
  return lhs.has_value() == rhs.has_value() && (!lhs.has_value() || SamePoint(*lhs, *rhs));
}

/// Whether \p subpath still holds exactly the geometry its source text parsed to.
bool MatchesSource(const EditableSubpath& subpath, const EditableSubpathSource& source) {
  return subpath.closed == source.closed && subpath.repeatedCloses == source.repeatedCloses &&
         std::ranges::equal(subpath.anchors, source.anchors,
                            [](const EditableAnchor& lhs, const EditableAnchor& rhs) {
                              return SamePoint(lhs.point, rhs.point) &&
                                     SameOptionalPoint(lhs.inHandle, rhs.inHandle) &&
                                     SameOptionalPoint(lhs.outHandle, rhs.outHandle);
                            });
}

/// Splits \p pathData before each moveto command. The first piece also keeps any text before the
/// first moveto. Path data letters `M` and `m` only ever name a moveto, so no tokenizing is needed.
std::vector<std::string_view> SplitBeforeMoveTos(std::string_view pathData) {
  std::vector<std::string_view> pieces;
  std::size_t start = 0;
  std::size_t next = pathData.find_first_of("Mm");
  while (next != std::string_view::npos) {
    next = pathData.find_first_of("Mm", next + 1u);
    const std::size_t end = next == std::string_view::npos ? pathData.size() : next;
    pieces.push_back(pathData.substr(start, end - start));
    start = end;
  }
  return pieces;
}

/// Records each subpath's original text from \p pathData. Leaves the subpaths without a source
/// when the data does not split into exactly one moveto per subpath, which happens when drawing
/// continues after a close without a moveto.
void AttachSubpathSources(std::string_view pathData, std::vector<EditableSubpath>& subpaths) {
  const std::vector<std::string_view> pieces = SplitBeforeMoveTos(pathData);
  if (subpaths.size() < 2u || pieces.size() != subpaths.size()) {
    return;
  }

  for (std::size_t i = 0; i < subpaths.size(); ++i) {
    const std::string_view text = pieces[i];
    const bool relativeMoveTo = i > 0u && text.front() == 'm';
    subpaths[i].source = EditableSubpathSource{
        .text = std::string(text),
        .anchors = subpaths[i].anchors,
        .closed = subpaths[i].closed,
        .repeatedCloses = subpaths[i].repeatedCloses,
        .relativeTo =
            relativeMoveTo ? std::make_optional(SubpathEndPoint(subpaths[i - 1u])) : std::nullopt,
        .endsData = i + 1u == subpaths.size(),
    };
  }
}

/// Whether \p subpath can be written as its original text: it is unchanged, and a relative moveto
/// at its start still resolves against the end of the same \p previous subpath, which is null for
/// the first one.
bool CanReuseSource(const EditableSubpath& subpath, const EditableSubpath* previous) {
  if (!subpath.source.has_value() || !MatchesSource(subpath, *subpath.source)) {
    return false;
  }
  const std::optional<Vector2d>& relativeTo = subpath.source->relativeTo;
  return !relativeTo.has_value() ||
         (previous != nullptr && SamePoint(*relativeTo, SubpathEndPoint(*previous)));
}

/// Whether \p subpath can be written without a moveto after the \p previous subpath, which is null
/// for the first one: its path data had none, and it still starts where \p previous closed.
bool CanOmitMoveTo(const EditableSubpath& subpath, const EditableSubpath* previous) {
  return subpath.implicitMoveTo && subpath.anchors.size() > 1u && previous != nullptr &&
         previous->closed && SamePoint(subpath.anchors.front().point, SubpathEndPoint(*previous));
}

/// Whether \p c separates path data tokens.
bool IsPathDataWhitespace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

/// Appends one subpath's data to \p out. Every piece starts with a moveto letter or a space,
/// so no separator is needed; a space still sets a canonical piece apart from its neighbors, while
/// consecutive authored pieces are joined exactly as they were written.
void AppendSubpathPiece(std::string_view data, bool separate, std::string& out) {
  if (separate && !out.empty() && !IsPathDataWhitespace(out.back())) {
    out += ' ';
  }
  out += data;
}

/// Nearest point of the segment from \p from to \p to, mapped into document space. Returns
/// nullopt for a degenerate straight segment.
std::optional<CurveNearestPoint> NearestPointOnSegment(const EditableAnchor& from,
                                                       const EditableAnchor& to,
                                                       const Transform2d& documentFromLocal,
                                                       const Vector2d& documentPoint) {
  const Vector2d start = documentFromLocal.transformPosition(from.point);
  const Vector2d end = documentFromLocal.transformPosition(to.point);
  if (!EditablePath::IsCubicSegment(from, to)) {
    if ((end - start).lengthSquared() <= kDegenerateSegmentLengthSquared) {
      return std::nullopt;
    }
    return NearestPointOnLine(start, end, documentPoint);
  }

  return NearestPointOnCubic(
      start, documentFromLocal.transformPosition(from.outHandle.value_or(from.point)),
      documentFromLocal.transformPosition(to.inHandle.value_or(to.point)), end, documentPoint);
}

}  // namespace

bool AreCoincident(const Vector2d& lhs, const Vector2d& rhs) {
  return std::hypot(lhs.x - rhs.x, lhs.y - rhs.y) <= 1e-9;
}

bool EditableAnchor::hasInHandle() const {
  return inHandle.has_value() && !AreCoincident(*inHandle, point);
}

bool EditableAnchor::hasOutHandle() const {
  return outHandle.has_value() && !AreCoincident(*outHandle, point);
}

bool EditableAnchor::isSmooth() const {
  if (!hasInHandle() || !hasOutHandle()) {
    return false;
  }
  const Vector2d outDirection = (*outHandle - point).normalize();
  const Vector2d inDirection = (point - *inHandle).normalize();
  return outDirection.dot(inDirection) >= 0.99;
}

EditableAnchor EditableAnchor::translated(const Vector2d& delta) const {
  return EditableAnchor{.point = point + delta,
                        .inHandle = Translated(inHandle, delta),
                        .outHandle = Translated(outHandle, delta)};
}

bool EditableAnchor::isCoincidentWith(const EditableAnchor& other) const {
  return AreCoincident(point, other.point) && AreCoincidentOptional(inHandle, other.inHandle) &&
         AreCoincidentOptional(outHandle, other.outHandle);
}

std::ostream& operator<<(std::ostream& os, const EditableAnchor& anchor) {
  os << "EditableAnchor(point=" << anchor.point;
  if (anchor.inHandle.has_value()) {
    os << ", in=" << *anchor.inHandle;
  }
  if (anchor.outHandle.has_value()) {
    os << ", out=" << *anchor.outHandle;
  }
  return os << ")";
}

std::size_t EditableSubpath::segmentCount() const {
  if (anchors.size() < 2u) {
    return 0u;
  }
  return closed ? anchors.size() : anchors.size() - 1u;
}

std::ostream& operator<<(std::ostream& os, const EditableAnchorRef& ref) {
  return os << "EditableAnchorRef(subpath=" << ref.subpath << ", anchor=" << ref.anchor << ")";
}

std::ostream& operator<<(std::ostream& os, EditablePathPart part) {
  switch (part) {
    case EditablePathPart::Anchor: return os << "Anchor";
    case EditablePathPart::InHandle: return os << "InHandle";
    case EditablePathPart::OutHandle: return os << "OutHandle";
  }
  return os;
}

std::ostream& operator<<(std::ostream& os, const EditablePointHit& hit) {
  return os << "EditablePointHit(" << hit.anchor << ", " << hit.part << ")";
}

double EditablePathHitParams::toleranceDocument() const {
  return tolerancePixels / std::max(pixelsPerDocUnit, 0.000001);
}

EditablePath::EditablePath(std::vector<EditableSubpath> subpaths)
    : subpaths_(std::move(subpaths)) {}

std::optional<EditablePath> EditablePath::FromPath(const Path& path) {
  std::vector<EditableSubpath> subpaths;
  for (const Path::Command& command : path.commands()) {
    if (command.verb == Path::Verb::MoveTo) {
      subpaths.push_back(
          EditableSubpath{.anchors = {EditableAnchor{.point = path.points()[command.pointIndex]}},
                          .implicitMoveTo = command.isInternal});
    } else if (!AppendDrawCommand(path, command, subpaths)) {
      return std::nullopt;
    }
  }

  if (subpaths.empty()) {
    return std::nullopt;
  }
  for (EditableSubpath& subpath : subpaths) {
    MergeClosingDuplicate(subpath);
  }
  return EditablePath(std::move(subpaths));
}

std::optional<EditablePath> EditablePath::Parse(std::string_view pathData) {
  ParseResult<Path> parsed = svg::parser::PathParser::Parse(pathData);
  if (parsed.hasError() || !parsed.hasResult()) {
    return std::nullopt;
  }
  std::optional<EditablePath> path = FromPath(parsed.result());
  if (path.has_value()) {
    AttachSubpathSources(pathData, path->subpaths_);
  }
  return path;
}

std::string EditablePath::toPathData() const {
  std::string result;
  const EditableSubpath* previous = nullptr;
  bool previousCanonical = false;
  bool keepTrailingWhitespace = false;
  for (const EditableSubpath& subpath : subpaths_) {
    if (subpath.anchors.empty()) {
      continue;
    }
    if (CanReuseSource(subpath, previous)) {
      AppendSubpathPiece(subpath.source->text, previousCanonical, result);
      previousCanonical = false;
      keepTrailingWhitespace = subpath.source->endsData;
    } else {
      const bool writeMoveTo = !CanOmitMoveTo(subpath, previous);
      AppendSubpathPiece(CanonicalSubpathData(subpath, writeMoveTo), /*separate=*/writeMoveTo,
                         result);
      previousCanonical = true;
      keepTrailingWhitespace = false;
    }
    previous = &subpath;
  }
  // A reused piece that no longer ends the data carries a separator meant for what followed it.
  while (!keepTrailingWhitespace && !result.empty() && IsPathDataWhitespace(result.back())) {
    result.pop_back();
  }
  return result;
}

bool EditablePath::IsCubicSegment(const EditableAnchor& from, const EditableAnchor& to) {
  return from.hasOutHandle() || to.hasInHandle();
}

bool EditablePath::contains(const EditableAnchorRef& ref) const {
  return ref.subpath < subpaths_.size() && ref.anchor < subpaths_[ref.subpath].anchors.size();
}

const EditableAnchor& EditablePath::anchor(const EditableAnchorRef& ref) const {
  return subpaths_[ref.subpath].anchors[ref.anchor];
}

EditableAnchor& EditablePath::anchor(const EditableAnchorRef& ref) {
  return subpaths_[ref.subpath].anchors[ref.anchor];
}

std::optional<EditablePointHit> EditablePath::hitTestPoints(
    const Vector2d& documentPoint, const EditablePathHitParams& params) const {
  const auto distanceTo = [&](const Vector2d& localPoint) {
    const Vector2d point = params.documentFromLocal.transformPosition(localPoint);
    return std::hypot(point.x - documentPoint.x, point.y - documentPoint.y);
  };

  std::optional<EditablePointHit> bestAnchor;
  double bestAnchorDistance = params.toleranceDocument();
  std::optional<EditablePointHit> bestHandle;
  double bestHandleDistance = bestAnchorDistance;
  const auto considerHandle = [&](const EditableAnchorRef& ref, EditablePathPart part,
                                  const Vector2d& handle) {
    if (const double distance = distanceTo(handle); distance <= bestHandleDistance) {
      bestHandle = EditablePointHit{.anchor = ref, .part = part};
      bestHandleDistance = distance;
    }
  };

  for (std::size_t s = 0; s < subpaths_.size(); ++s) {
    const std::vector<EditableAnchor>& anchors = subpaths_[s].anchors;
    for (std::size_t i = 0; i < anchors.size(); ++i) {
      const EditableAnchorRef ref{.subpath = s, .anchor = i};
      const EditableAnchor& anchor = anchors[i];
      if (const double distance = distanceTo(anchor.point); distance <= bestAnchorDistance) {
        bestAnchor = EditablePointHit{.anchor = ref, .part = EditablePathPart::Anchor};
        bestAnchorDistance = distance;
      }
      // Handles coincident with their anchor are not grab targets.
      if (anchor.hasInHandle()) {
        considerHandle(ref, EditablePathPart::InHandle, *anchor.inHandle);
      }
      if (anchor.hasOutHandle()) {
        considerHandle(ref, EditablePathPart::OutHandle, *anchor.outHandle);
      }
    }
  }

  if (bestAnchor.has_value() && bestAnchorDistance <= bestHandleDistance) {
    return bestAnchor;
  }
  return bestHandle.has_value() ? bestHandle : bestAnchor;
}

std::optional<EditableSegmentHit> EditablePath::hitTestSegments(
    const Vector2d& documentPoint, const EditablePathHitParams& params) const {
  std::optional<EditableSegmentHit> best;
  const double toleranceDocument = params.toleranceDocument();
  double bestDistanceSquared = toleranceDocument * toleranceDocument;
  for (std::size_t s = 0; s < subpaths_.size(); ++s) {
    const EditableSubpath& subpath = subpaths_[s];
    for (std::size_t i = 0; i < subpath.segmentCount(); ++i) {
      const std::optional<CurveNearestPoint> nearest = NearestPointOnSegment(
          subpath.anchors[i], subpath.anchors[(i + 1u) % subpath.anchors.size()],
          params.documentFromLocal, documentPoint);
      if (nearest.has_value() && nearest->distanceSquared < bestDistanceSquared) {
        bestDistanceSquared = nearest->distanceSquared;
        best = EditableSegmentHit{.from = {.subpath = s, .anchor = i}, .t = nearest->t};
      }
    }
  }
  return best;
}

EditableAnchorRef EditablePath::insertAnchor(const EditableSegmentHit& hit) {
  UTILS_RELEASE_ASSERT_MSG(hit.from.subpath < subpaths_.size() &&
                               hit.from.anchor < subpaths_[hit.from.subpath].segmentCount(),
                           "insertAnchor needs the start anchor of a segment");
  std::vector<EditableAnchor>& anchors = subpaths_[hit.from.subpath].anchors;
  EditableAnchor& from = anchors[hit.from.anchor];
  EditableAnchor& to = anchors[(hit.from.anchor + 1u) % anchors.size()];

  EditableAnchor inserted;
  if (IsCubicSegment(from, to)) {
    const auto [left, right] = SplitCubic(from.point, from.outHandle.value_or(from.point),
                                          to.inHandle.value_or(to.point), to.point, hit.t);
    inserted = EditableAnchor{.point = left[3], .inHandle = left[2], .outHandle = right[1]};
    from.outHandle = left[1];
    to.inHandle = right[2];
  } else {
    inserted.point = from.point + (to.point - from.point) * hit.t;
  }

  const EditableAnchorRef insertedRef{.subpath = hit.from.subpath, .anchor = hit.from.anchor + 1u};
  anchors.insert(anchors.begin() + static_cast<std::ptrdiff_t>(insertedRef.anchor),
                 std::move(inserted));
  return insertedRef;
}

bool EditablePath::removeAnchor(const EditableAnchorRef& ref) {
  if (!contains(ref)) {
    return false;
  }

  std::vector<EditableAnchor>& anchors = subpaths_[ref.subpath].anchors;
  anchors.erase(anchors.begin() + static_cast<std::ptrdiff_t>(ref.anchor));
  if (anchors.empty()) {
    subpaths_.erase(subpaths_.begin() + static_cast<std::ptrdiff_t>(ref.subpath));
  }
  return true;
}

bool EditablePath::convertToCorner(const EditableAnchorRef& ref) {
  EditableAnchor& target = anchor(ref);
  if (!target.inHandle.has_value() && !target.outHandle.has_value()) {
    return false;
  }
  target.inHandle.reset();
  target.outHandle.reset();
  return true;
}

bool EditablePath::convertToSmooth(const EditableAnchorRef& ref) {
  EditableAnchor& target = anchor(ref);
  if (target.isSmooth()) {
    return false;
  }

  const std::optional<EditableAnchorRef> previous = previousAnchor(ref);
  const std::optional<EditableAnchorRef> next = nextAnchor(ref);
  const Vector2d previousPoint = previous.has_value() ? anchor(*previous).point : target.point;
  const Vector2d nextPoint = next.has_value() ? anchor(*next).point : target.point;
  const Vector2d chord = nextPoint - previousPoint;
  const double chordLength = std::hypot(chord.x, chord.y);
  if (chordLength <= 1e-9) {
    return false;
  }

  const Vector2d direction = chord / chordLength;
  EditableAnchor smooth = target;
  if (previous.has_value()) {
    const double inLength =
        std::hypot(target.point.x - previousPoint.x, target.point.y - previousPoint.y) / 3.0;
    smooth.inHandle = target.point - direction * inLength;
  }
  if (next.has_value()) {
    const double outLength =
        std::hypot(nextPoint.x - target.point.x, nextPoint.y - target.point.y) / 3.0;
    smooth.outHandle = target.point + direction * outLength;
  }
  if (target.isCoincidentWith(smooth)) {
    return false;
  }
  target = smooth;
  return true;
}

bool EditablePath::moveAnchor(const EditableAnchorRef& ref, const EditableAnchor& start,
                              const Vector2d& delta) {
  EditableAnchor& target = anchor(ref);
  const EditableAnchor moved = start.translated(delta);
  if (target.isCoincidentWith(moved)) {
    return false;
  }
  target = moved;
  return true;
}

bool EditablePath::moveHandle(const EditableAnchorRef& ref, EditableHandleSide side,
                              const Vector2d& target, std::optional<double> coupledOppositeLength) {
  EditableAnchor& current = anchor(ref);
  EditableAnchor next = current;
  next.handle(side) = target;

  const Vector2d handleDirection = target - current.point;
  const double handleLength = std::hypot(handleDirection.x, handleDirection.y);
  if (coupledOppositeLength.has_value() && handleLength > 1e-9) {
    next.handle(Opposite(side)) =
        current.point - (handleDirection / handleLength) * *coupledOppositeLength;
  }

  if (current.isCoincidentWith(next)) {
    return false;
  }
  current = next;
  return true;
}

std::optional<EditableAnchorRef> EditablePath::previousAnchor(const EditableAnchorRef& ref) const {
  const EditableSubpath& subpath = subpaths_[ref.subpath];
  if (ref.anchor > 0u) {
    return EditableAnchorRef{.subpath = ref.subpath, .anchor = ref.anchor - 1u};
  }
  if (subpath.closed && subpath.anchors.size() > 1u) {
    return EditableAnchorRef{.subpath = ref.subpath, .anchor = subpath.anchors.size() - 1u};
  }
  return std::nullopt;
}

std::optional<EditableAnchorRef> EditablePath::nextAnchor(const EditableAnchorRef& ref) const {
  const EditableSubpath& subpath = subpaths_[ref.subpath];
  if (ref.anchor + 1u < subpath.anchors.size()) {
    return EditableAnchorRef{.subpath = ref.subpath, .anchor = ref.anchor + 1u};
  }
  if (subpath.closed && subpath.anchors.size() > 1u) {
    return EditableAnchorRef{.subpath = ref.subpath, .anchor = 0u};
  }
  return std::nullopt;
}

}  // namespace donner::editor
