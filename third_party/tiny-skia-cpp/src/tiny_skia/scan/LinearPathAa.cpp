// Integrate polygon spans in device coordinates. Curves use the existing monotone edge walker.
#include "tiny_skia/scan/LinearPathAa.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "tiny_skia/EdgeBuilder.h"

namespace tiny_skia::scan::path_aa {
namespace {

// Orient the endpoints top to bottom. Reversing a contour changes only its winding.
struct Line {
  Point top;
  Point bottom;
  int winding;

  double at(double y) const {
    const double t = (y - top.y) / (static_cast<double>(bottom.y) - top.y);
    return top.x + t * (static_cast<double>(bottom.x) - top.x);
  }
};

// The two endpoints of a line in one vertical interval between events.
struct Boundary {
  double x0;
  double x1;
  int winding;

  // Average length of [left, right] to the left of the moving edge. Between the
  // pixel walls this length varies linearly. Beyond the right wall it is constant.
  double covered(double left, double right) const {
    const auto [low, high] = std::minmax(x0, x1);
    if (high <= left) return 0;
    if (low >= right) return right - left;
    if (low >= left && high <= right) return ((low - left) + (high - left)) * 0.5;
    const double a = std::max(low, left);
    const double b = std::min(high, right);
    const double ramp = (b - a) * ((a - left) + (b - left)) * 0.5;
    return (ramp + (high - b) * (right - left)) / (high - low);
  }
};

AlphaU8 quantize(double area) {
  return static_cast<AlphaU8>(std::round(std::clamp(area, 0.0, 1.0) * 255.0));
}

bool isVerticalRun(const std::vector<Line>& edges) {
  if (edges.size() != 2) return false;
  const Line& a = edges[0];
  const Line& b = edges[1];
  return a.top.x == a.bottom.x && b.top.x == b.bottom.x && a.winding != b.winding &&
         a.top.y == b.top.y && a.bottom.y == b.bottom.y;
}

// Emit a vertically constant interior in one call. The two fractional end rows still go through
// the area integrator, so fractional clips and corners use the same rounding as polygons.
int blitVerticalRun(const std::vector<Line>& edges, const Rect& clip, int y, double bottom,
                    Blitter& blitter) {
  if (!isVerticalRun(edges) || y < edges[0].top.y) return 0;
  const Line& a = edges[0];
  const Line& b = edges[1];
  const int height = static_cast<int>(std::floor(std::min<double>(bottom, a.bottom.y))) - y;
  if (height <= 0) return 0;
  const double left = std::max(clip.left(), std::min(a.top.x, b.top.x));
  const double right = std::min(clip.right(), std::max(a.top.x, b.top.x));
  if (right <= left) return height;

  const int first = static_cast<int>(std::ceil(left));
  const int last = static_cast<int>(std::floor(right));
  if (first > last) {
    blitter.blitV(static_cast<std::uint32_t>(last), static_cast<std::uint32_t>(y),
                  static_cast<LengthU32>(height), quantize(right - left));
  } else {
    blitter.blitAntiRect(first - 1, y, last - first, height, quantize(first - left),
                         quantize(right - last));
  }
  return height;
}

// The last fractional pixel and first fractional pixel can be in the same column.
// Subtracting two integrals handles both that case and fractional device clips.
class CoverageRow {
 public:
  CoverageRow(double left, double right)
      : left_(left), right_(right), origin_(static_cast<int>(std::floor(left))),
        cells_(static_cast<std::size_t>(std::ceil(right) - origin_)) {}

  void addSpan(const Boundary& left, const Boundary& right, double height) {
    const double from = std::max(left_, std::min(left.x0, left.x1));
    const double to = std::min(right_, std::max(right.x0, right.x1));
    if (from >= to) return;
    const int first = static_cast<int>(std::floor(from));
    const int limit = static_cast<int>(std::ceil(to));
    for (int x = first; x < limit; ++x) {
      const double a = std::max(left_, static_cast<double>(x));
      const double b = std::min(right_, static_cast<double>(x + 1));
      cells_[static_cast<std::size_t>(x - origin_)] +=
          height * (right.covered(a, b) - left.covered(a, b));
    }
  }

  void flush(Blitter& blitter, std::uint32_t y) {
    std::size_t i = 0;
    while (i < cells_.size()) {
      const AlphaU8 alpha = quantize(cells_[i]);
      const auto x = static_cast<std::uint32_t>(origin_) + static_cast<std::uint32_t>(i);
      const std::size_t first = i++;
      if (alpha == 255) {
        while (i < cells_.size() && quantize(cells_[i]) == 255) ++i;
        blitter.blitH(x, y, static_cast<LengthU32>(i - first));
      } else if (alpha != 0) {
        blitter.blitAntiH2(x, y, alpha, 0);
      }
    }
    std::fill(cells_.begin(), cells_.end(), 0.0);
  }

 private:
  double left_;
  double right_;
  int origin_;
  std::vector<double> cells_;
};

// Crossing events split the row into trapezoids whose left/right order is fixed.
// Vertices alone do not suffice for self-intersecting paths, even within a single row.
void addCrossing(const Line& a, const Line& b, double top, double bottom,
                 std::vector<double>& cuts) {
  const double lo = std::max({top, static_cast<double>(a.top.y), static_cast<double>(b.top.y)});
  const double hi = std::min({bottom, static_cast<double>(a.bottom.y),
                             static_cast<double>(b.bottom.y)});
  if (lo >= hi) return;
  const double start = a.at(lo) - b.at(lo);
  const double end = a.at(hi) - b.at(hi);
  if ((start < 0 && end > 0) || (start > 0 && end < 0)) {
    cuts.push_back(lo + (hi - lo) * (start / (start - end)));
  }
}

struct ActiveLine {
  const Line* line;
  double minX;
  double maxX;
};

// Preflight the whole path before touching a destination pixel. Compute crossing events
// once for the clipped height, so a tall pair of overlapping edges is considered only once.
// If the arrangement is too expensive, the caller keeps its existing scan converter.
constexpr std::size_t kMaxEventCount = 1u << 16;
constexpr std::size_t kMaxRowWork = LinearPathBudget::kMaxRowWork;

// Count candidate pairs in O(n log n), using the same half-open X intervals as the
// crossing walk. Stop counting as soon as the frame cannot afford this path. Even a
// rejected path never enters a quadratic loop without reserving the entire loop first.
bool reserveCrossings(const std::vector<ActiveLine>& bounds, LinearPathBudget& budget) {
  std::size_t checks = 0;
  for (auto current = bounds.begin(); current != bounds.end(); ++current) {
    const auto first = current + 1;
    const auto last = std::lower_bound(first, bounds.end(), current->maxX,
        [](const ActiveLine& edge, double end) { return edge.minX < end; });
    checks += static_cast<std::size_t>(last - first);
    if (checks > budget.remainingChecks()) break;
  }
  return budget.reserveChecks(checks);
}

bool collectCuts(const std::vector<Line>& lines, double top, double bottom, double width,
                 std::vector<double>& cuts, LinearPathBudget& budget) {
  std::vector<ActiveLine> bounds;
  const double rows = std::ceil(bottom) - std::floor(top);
  if (rows > 32767) return budget.decline();

  // Charge allocation once, then span accumulation, flushing and clearing each row.
  // The vertical fast path integrates at most its two fractional end rows. Use the
  // same predicate as the blitter and multiply in double before any integer conversion.
  const double integratedRows = isVerticalRun(lines) ? std::min(2.0, rows) : rows;
  double work = width * (1.0 + 3.0 * integratedRows);
  if (work > kMaxRowWork) return budget.decline();

  // A strip can contain every edge. Charge the logarithmic sorting cost for each
  // active edge in each row, and again for every strip introduced by a cut.
  const double edgeCost = 1.0 + static_cast<double>(std::bit_width(lines.size()));
  for (const auto& line : lines) {
    const double lo = std::max<double>(top, line.top.y);
    const double hi = std::min<double>(bottom, line.bottom.y);
    if (lo >= hi) continue;
    const double x0 = line.at(lo);
    const double x1 = line.at(hi);
    // Each edge visits at most this many rows and crosses at most this many columns.
    work += edgeCost * (std::ceil(hi) - std::floor(lo)) +
            std::min(width, std::abs(x1 - x0));
    if (work > kMaxRowWork || bounds.size() >= kMaxEventCount) return budget.decline();
    bounds.push_back({&line, std::min(x0, x1), std::max(x0, x1)});
    if (lo > top) cuts.push_back(lo);
    if (hi < bottom) cuts.push_back(hi);
    if (cuts.size() > kMaxEventCount) return budget.decline();
  }

  std::sort(bounds.begin(), bounds.end(),
            [](const ActiveLine& a, const ActiveLine& b) { return a.minX < b.minX; });
  if (!reserveCrossings(bounds, budget)) return false;
  for (std::size_t i = 0; i < bounds.size(); ++i) {
    for (std::size_t j = i + 1; j < bounds.size() && bounds[j].minX < bounds[i].maxX; ++j) {
      addCrossing(*bounds[i].line, *bounds[j].line, top, bottom, cuts);
      if (cuts.size() > kMaxEventCount) return budget.decline();
    }
  }
  std::sort(cuts.begin(), cuts.end());
  cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
  // A cut can subdivide one row, revisiting all its edges and the full span width.
  // The baseline cost of clearing and flushing one clipped row is independent of cuts.
  const double extra = (width + edgeCost * static_cast<double>(bounds.size())) * cuts.size();
  if (!(work + extra <= kMaxRowWork)) return budget.decline();
  return budget.reserveRows(static_cast<std::size_t>(std::ceil(work + extra)));
}

// Within each strip, only the boundaries where the fill state toggles contribute to area.
void addStrip(const std::vector<const Line*>& active, double top, double bottom,
              FillRule rule, std::vector<Boundary>& boundaries, CoverageRow& row) {
  const double middle = (top + bottom) * 0.5;
  boundaries.clear();
  for (const Line* edge : active) {
    const Line& line = *edge;
    if (middle < line.top.y || middle >= line.bottom.y) continue;
    boundaries.push_back({line.at(top), line.at(bottom), line.winding});
  }
  std::sort(boundaries.begin(), boundaries.end(), [](const Boundary& a, const Boundary& b) {
    return a.x0 + a.x1 < b.x0 + b.x1;
  });
  int winding = 0;
  const Boundary* left = nullptr;
  for (const auto& edge : boundaries) {
    winding += edge.winding;
    const bool filled = rule == FillRule::Winding ? winding != 0 : winding % 2 != 0;
    if (filled && !left) {
      left = &edge;
    } else if (!filled && left) {
      row.addSpan(*left, edge, bottom - top);
      left = nullptr;
    }
  }
}

void integrateRow(const std::vector<const Line*>& active, double top, double bottom, FillRule rule,
                  std::vector<Boundary>& boundaries, const std::vector<double>& cuts,
                  CoverageRow& row) {
  auto next = std::upper_bound(cuts.begin(), cuts.end(), top);
  while (next != cuts.end() && *next < bottom) {
    addStrip(active, top, *next, rule, boundaries, row);
    top = *next++;
  }
  addStrip(active, top, bottom, rule, boundaries, row);
}

std::vector<Line> sortedLines(const Path& path) {
  std::vector<Line> edges;
  edges.reserve(path.points().size());
  auto iter = pathIter(path);
  while (const auto edge = iter.next()) {
    const Point a = edge->points[0];
    const Point b = edge->points[1];
    if (a.y < b.y) {
      edges.push_back({a, b, 1});
    } else if (a.y > b.y) {
      edges.push_back({b, a, -1});
    }
  }
  std::sort(edges.begin(), edges.end(),
            [](const Line& a, const Line& b) { return a.top.y < b.top.y; });
  return edges;
}

}  // namespace

bool tryFillLinearPath(const Path& path, FillRule rule, const Rect& clip, int startY, int stopY,
                       Blitter& blitter, LinearPathBudget* polygonBudget) {
  if (polygonBudget && polygonBudget->declined()) return polygonBudget->decline();
  if (path.points().size() > kMaxEventCount) return false;
  if (std::any_of(path.verbs().begin(), path.verbs().end(), [](PathVerb verb) {
        return verb == PathVerb::Quad || verb == PathVerb::Cubic;
      })) {
    return false;
  }
  // Outside the range where the input represents single pixels, keep the geometric
  // clipper's handling of extreme coordinates before device-space arithmetic.
  for (const auto& point : path.points()) {
    if (!(std::abs(point.x) <= 0x1p24f && std::abs(point.y) <= 0x1p24f)) return false;
  }
  const auto bounds = path.bounds();
  const double left = std::max(clip.left(), bounds.left());
  const double right = std::min(clip.right(), bounds.right());
  const double top = std::max<double>(clip.top(), startY);
  const double bottom = std::min<double>(clip.bottom(), stopY);
  if (right <= left || bottom <= top) return true;

  const std::vector<Line> edges = sortedLines(path);
  std::vector<const Line*> active;
  std::vector<double> cuts;
  const double columns = std::ceil(right) - std::floor(left);
  LinearPathBudget standalone;
  LinearPathBudget& budget = polygonBudget ? *polygonBudget : standalone;
  if (!collectCuts(edges, top, bottom, columns, cuts, budget)) return false;
  std::vector<Boundary> boundaries;
  CoverageRow row(left, right);
  auto next = edges.begin();
  for (int y = static_cast<int>(std::floor(top)); y < bottom; ++y) {
    if (y >= top) {
      const int count = blitVerticalRun(edges, clip, y, bottom, blitter);
      if (count > 0) {
        y += count - 1;
        continue;
      }
    }
    const double lo = std::max<double>(y, top);
    const double hi = std::min<double>(y + 1, bottom);
    std::erase_if(active, [lo](const Line* a) { return a->bottom.y <= lo; });
    while (next != edges.end() && next->top.y < hi) {
      if (next->bottom.y > lo) active.push_back(&*next);
      ++next;
    }
    if (active.empty()) continue;
    integrateRow(active, lo, hi, rule, boundaries, cuts, row);
    row.flush(blitter, static_cast<std::uint32_t>(y));
  }
  return true;
}

}  // namespace tiny_skia::scan::path_aa
