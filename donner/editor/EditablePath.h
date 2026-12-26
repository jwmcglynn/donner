#pragma once
/// @file
///
/// Anchor-and-handle editing model of SVG path data, shared by the editor's path tools. Path data
/// parses into subpaths of anchors, edits change only the model (never the document), and the
/// result serializes back to `d`.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/Path.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"

namespace donner::editor {

/// Whether two points are the same point for editing purposes (within 1e-9 units). Handles that
/// coincide with their anchor this way are treated as absent.
///
/// @param lhs First point.
/// @param rhs Second point.
[[nodiscard]] bool AreCoincident(const Vector2d& lhs, const Vector2d& rhs);

/// Selects one of an anchor's two Bezier handles.
enum class EditableHandleSide : std::uint8_t {
  In,   //!< The handle shaping the segment that ends at the anchor.
  Out,  //!< The handle shaping the segment that starts at the anchor.
};

/// One on-curve point of an editable path, with optional Bezier handles, in the path's local
/// coordinates.
///
/// A segment between two anchors is a cubic when the start anchor's outgoing handle or the end
/// anchor's incoming handle is meaningful (see \ref hasInHandle), and a straight line otherwise.
struct EditableAnchor {
  Vector2d point = Vector2d::Zero();  //!< On-curve position.
  std::optional<Vector2d> inHandle;   //!< Control point of the segment ending here, if any.
  std::optional<Vector2d> outHandle;  //!< Control point of the segment starting here, if any.

  /// Whether the incoming handle is set and not coincident with the anchor.
  [[nodiscard]] bool hasInHandle() const;
  /// Whether the outgoing handle is set and not coincident with the anchor.
  [[nodiscard]] bool hasOutHandle() const;
  /// Whether either handle is meaningful. An anchor without meaningful handles is a corner.
  [[nodiscard]] bool hasHandles() const { return hasInHandle() || hasOutHandle(); }

  /// Whether the anchor is smooth: both handles are meaningful and point in opposite directions
  /// through the anchor (the cosine between them is at least 0.99).
  [[nodiscard]] bool isSmooth() const;

  /// The handle on \p side.
  /// @param side Which handle.
  [[nodiscard]] const std::optional<Vector2d>& handle(EditableHandleSide side) const {
    return side == EditableHandleSide::In ? inHandle : outHandle;
  }

  /// The handle on \p side.
  /// @param side Which handle.
  [[nodiscard]] std::optional<Vector2d>& handle(EditableHandleSide side) {
    return side == EditableHandleSide::In ? inHandle : outHandle;
  }

  /// A copy of this anchor with the point and any handles moved by \p delta.
  /// @param delta Offset in local coordinates.
  [[nodiscard]] EditableAnchor translated(const Vector2d& delta) const;

  /// Whether this anchor and \p other have coincident points and handles (see \ref AreCoincident)
  /// and the same set of present handles.
  /// @param other Anchor to compare with.
  [[nodiscard]] bool isCoincidentWith(const EditableAnchor& other) const;

  /// Ostream output operator for test diagnostics.
  friend std::ostream& operator<<(std::ostream& os, const EditableAnchor& anchor);
};

/// The path data one subpath of a multi-subpath path was parsed from, kept so that the subpath
/// serializes back to exactly that text while it is unedited.
struct EditableSubpathSource {
  /// The subpath's original path data, from its moveto up to the next subpath's moveto. It keeps
  /// the separators after the subpath, and for the first subpath any leading whitespace.
  std::string text;
  /// The anchors \ref text parsed to, compared exactly against the subpath's current anchors to
  /// tell whether it was edited.
  std::vector<EditableAnchor> anchors;
  bool closed = false;          //!< Whether \ref text closed the subpath.
  uint16_t repeatedCloses = 0;  //!< Repeated closepaths after the first in \ref text.
  /// For text that starts with a relative moveto, the end point of the previous subpath that the
  /// moveto is relative to. The text is reused only while that end point is unchanged.
  std::optional<Vector2d> relativeTo;
  /// Whether \ref text ends the original data, so its trailing whitespace is the data's own
  /// rather than a separator before a following subpath.
  bool endsData = false;
};

/// One subpath of an editable path: an ordered run of anchors, open or closed.
struct EditableSubpath {
  std::vector<EditableAnchor> anchors;  //!< Anchors in drawing order.
  bool closed = false;          //!< Whether a segment joins the last anchor back to the first.
  uint16_t repeatedCloses = 0;  //!< Repeated closepaths after the first `Z`.
  /// Whether the path data has no moveto for this subpath, because it follows a closepath and
  /// starts at the same point as the subpath before it.
  bool implicitMoveTo = false;
  /// Original path data, set by \ref EditablePath::Parse when the data has several subpaths.
  std::optional<EditableSubpathSource> source;

  /// Number of segments: one fewer than the anchors when open, one per anchor when closed.
  [[nodiscard]] std::size_t segmentCount() const;
};

/// Addresses one anchor of an \ref EditablePath.
struct EditableAnchorRef {
  std::size_t subpath = 0;  //!< Index into \ref EditablePath::subpaths.
  std::size_t anchor = 0;   //!< Index into the subpath's anchors.

  /// Equality operator.
  bool operator==(const EditableAnchorRef&) const = default;

  /// Ostream output operator for test diagnostics.
  friend std::ostream& operator<<(std::ostream& os, const EditableAnchorRef& ref);
};

/// The part of an anchor that a point hit test found.
enum class EditablePathPart : std::uint8_t {
  Anchor,     //!< The on-curve point.
  InHandle,   //!< The incoming handle.
  OutHandle,  //!< The outgoing handle.
};

/// Ostream output operator for \ref EditablePathPart.
std::ostream& operator<<(std::ostream& os, EditablePathPart part);

/// Result of \ref EditablePath::hitTestPoints.
struct EditablePointHit {
  EditableAnchorRef anchor;                          //!< The anchor that was hit.
  EditablePathPart part = EditablePathPart::Anchor;  //!< Which part of it.

  /// Equality operator.
  bool operator==(const EditablePointHit&) const = default;

  /// Ostream output operator for test diagnostics.
  friend std::ostream& operator<<(std::ostream& os, const EditablePointHit& hit);
};

/// Result of \ref EditablePath::hitTestSegments: the segment that starts at \ref from (and ends at
/// the next anchor, wrapping to the first for a closed subpath's closing segment).
struct EditableSegmentHit {
  EditableAnchorRef from;  //!< Start anchor of the segment.
  double t = 0.0;          //!< Curve parameter of the nearest point on the segment, in [0, 1].
};

/// How \ref EditablePath hit tests map the path into document space and how close a pointer must
/// be to count as a hit.
struct EditablePathHitParams {
  /// Maps the path's local coordinates into the document space of the query point.
  Transform2d documentFromLocal;
  /// Screen pixels per document unit at the current zoom.
  double pixelsPerDocUnit = 1.0;
  /// Hit radius in screen pixels, stable across zoom levels.
  double tolerancePixels = 0.0;

  /// Hit radius converted to document units.
  [[nodiscard]] double toleranceDocument() const;
};

/// Editable view of SVG path data as subpaths of anchors with Bezier handles.
///
/// Lines and cubics round-trip through \ref Parse and \ref toPathData with the same geometry.
/// Quadratics become exact cubics, and arcs become the cubics the path parser approximates them
/// with. When a closed subpath of three or more anchors ends with a segment back onto its first
/// anchor (the form \ref toPathData writes for a curved close), that last anchor folds into the
/// first, which takes its incoming handle; an explicit straight close such as `L 0 0 Z` back to
/// `M 0 0` therefore serializes as a bare `Z`. A closed subpath of only two anchors is left
/// unfolded, so a single-segment loop keeps its curve.
///
/// Any number of subpaths, each open or closed, are supported. When parsed data has several
/// subpaths, each subpath remembers its original text (see \ref EditableSubpathSource), and
/// \ref toPathData writes an unedited subpath back byte for byte, so editing one subpath of a
/// compound path leaves the others as authored.
class EditablePath {
public:
  /// Create an empty path.
  EditablePath() = default;

  /// Create a path from existing subpaths.
  /// @param subpaths Subpaths in drawing order.
  explicit EditablePath(std::vector<EditableSubpath> subpaths);

  /// Build the model from parsed path geometry.
  ///
  /// @param path Parsed path.
  /// @return The model, or nullopt when the path has no anchors.
  [[nodiscard]] static std::optional<EditablePath> FromPath(const Path& path);

  /// Parse SVG path data.
  ///
  /// @param pathData Contents of a `d` attribute.
  /// @return The model, or nullopt when the data has a parse error or no anchors.
  [[nodiscard]] static std::optional<EditablePath> Parse(std::string_view pathData);

  /// Serialize to SVG path data, using absolute `M`, `L`, `C` and `Z` commands separated by
  /// single spaces. A curved closing segment is written as an explicit `C` back to the first
  /// anchor before `Z`. A subpath that still matches its \ref EditableSubpath::source is written
  /// as its original text instead, joined to a neighboring original piece with no added bytes; a
  /// single space separates a canonical piece from its neighbors. A subpath with an
  /// \ref EditableSubpath::implicitMoveTo is written without `M` while it still starts where the
  /// closed subpath before it does, because an `M` would add a vertex, and so a marker.
  [[nodiscard]] std::string toPathData() const;

  /// Whether the segment from \p from to \p to is a cubic rather than a straight line.
  ///
  /// @param from Start anchor.
  /// @param to End anchor.
  [[nodiscard]] static bool IsCubicSegment(const EditableAnchor& from, const EditableAnchor& to);

  /// The subpaths, in drawing order.
  [[nodiscard]] const std::vector<EditableSubpath>& subpaths() const { return subpaths_; }

  /// Mutable access to the subpaths.
  [[nodiscard]] std::vector<EditableSubpath>& subpaths() { return subpaths_; }

  /// Whether \p ref addresses an anchor of this path.
  /// @param ref Anchor address.
  [[nodiscard]] bool contains(const EditableAnchorRef& ref) const;

  /// The anchor at \p ref, which must be valid (see \ref contains).
  /// @param ref Anchor address.
  [[nodiscard]] const EditableAnchor& anchor(const EditableAnchorRef& ref) const;

  /// The anchor at \p ref, which must be valid (see \ref contains).
  /// @param ref Anchor address.
  [[nodiscard]] EditableAnchor& anchor(const EditableAnchorRef& ref);

  /// Find the anchor or meaningful handle nearest to \p documentPoint within the hit radius.
  ///
  /// Anchors win ties with handles; a handle must be strictly closer to take the hit. Among equally
  /// close anchors (or handles) the last in drawing order wins.
  ///
  /// @param documentPoint Query point in document space.
  /// @param params Local-to-document mapping and hit radius.
  [[nodiscard]] std::optional<EditablePointHit> hitTestPoints(
      const Vector2d& documentPoint, const EditablePathHitParams& params) const;

  /// Find the segment nearest to \p documentPoint within the hit radius, including the closing
  /// segment of each closed subpath. Zero-length straight segments are never hit. Among equally
  /// close segments the first in drawing order wins.
  ///
  /// @param documentPoint Query point in document space.
  /// @param params Local-to-document mapping and hit radius.
  [[nodiscard]] std::optional<EditableSegmentHit> hitTestSegments(
      const Vector2d& documentPoint, const EditablePathHitParams& params) const;

  /// Insert an anchor on a segment without changing the path's shape. A cubic is split by de
  /// Casteljau subdivision, which also shortens the neighboring handles; a line gains a corner.
  ///
  /// @param hit Segment and parameter at which to insert, as from \ref hitTestSegments. The
  /// start anchor must begin a segment: its index is below the subpath's segment count.
  /// @return Address of the inserted anchor.
  EditableAnchorRef insertAnchor(const EditableSegmentHit& hit);

  /// Remove an anchor and join its neighbors with one segment shaped by the previous anchor's
  /// outgoing handle and the next anchor's incoming handle. Removing an open subpath's end anchor
  /// shortens it. A subpath left with no anchors is removed.
  ///
  /// @param ref Anchor to remove.
  /// @return false when \p ref is not a valid anchor.
  bool removeAnchor(const EditableAnchorRef& ref);

  /// Make an anchor a corner by removing both handles.
  ///
  /// @param ref Anchor to convert.
  /// @return true when a handle was removed.
  bool convertToCorner(const EditableAnchorRef& ref);

  /// Make an anchor smooth by giving it opposite handles parallel to the chord between its
  /// neighbors, each one third of the distance to its own neighbor. The ends of an open subpath
  /// get only the handle facing their one neighbor; closed subpaths wrap around.
  ///
  /// @param ref Anchor to convert.
  /// @return true when the anchor changed; false when it was already smooth, already had these
  /// handles, or its neighbors give no direction.
  bool convertToSmooth(const EditableAnchorRef& ref);

  /// Move an anchor together with its handles to \p start translated by \p delta. Taking the
  /// anchor as it was when a drag began keeps repeated moves from accumulating drift.
  ///
  /// @param ref Anchor to move.
  /// @param start The anchor as it was when the move began.
  /// @param delta Offset from \p start, in local coordinates.
  /// @return true when the anchor changed.
  bool moveAnchor(const EditableAnchorRef& ref, const EditableAnchor& start, const Vector2d& delta);

  /// Move one handle to \p target. With \p coupledOppositeLength, the opposite handle turns to stay
  /// collinear through the anchor at that length; without it, the opposite handle stays put.
  ///
  /// @param ref Anchor whose handle moves.
  /// @param side Which handle moves.
  /// @param target New handle position, in local coordinates.
  /// @param coupledOppositeLength Length of the opposite handle to keep aligned, if coupled.
  /// @return true when the anchor changed.
  bool moveHandle(const EditableAnchorRef& ref, EditableHandleSide side, const Vector2d& target,
                  std::optional<double> coupledOppositeLength);

private:
  /// The anchor before \p ref in its subpath, wrapping for closed subpaths.
  /// @param ref Anchor address, which must be valid.
  [[nodiscard]] std::optional<EditableAnchorRef> previousAnchor(const EditableAnchorRef& ref) const;
  /// The anchor after \p ref in its subpath, wrapping for closed subpaths.
  /// @param ref Anchor address, which must be valid.
  [[nodiscard]] std::optional<EditableAnchorRef> nextAnchor(const EditableAnchorRef& ref) const;

  std::vector<EditableSubpath> subpaths_;
};

}  // namespace donner::editor
