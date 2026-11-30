#pragma once
/// @file
/// Workload inputs for the scheduler peer benchmark: calibrated busy bodies, synthetic trees and
/// heavy-tailed item costs. Everything is deterministic for a fixed seed, so every peer runs the
/// same work and each result can be checked against the serial computation.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace donner::benchmarks {

/// A busy body that costs a calibrated number of nanoseconds and returns a value that depends on
/// every round, so the compiler cannot remove it.
class BusyBody {
public:
  /// Calibrates the rounds per nanosecond on the calling thread. Call once per process, before
  /// any timed region.
  static void Calibrate();

  /// Runs about \p nanoseconds of work seeded by \p seed and returns its result.
  [[nodiscard]] static std::uint64_t Run(std::uint64_t seed, double nanoseconds);

  /// Runs exactly \p rounds of the inner step, independent of calibration, so its time follows the
  /// core's speed.
  [[nodiscard]] static std::uint64_t RunRounds(std::uint64_t seed, std::uint64_t rounds);

  /// Rounds of the inner step that cost one nanosecond on this machine.
  [[nodiscard]] static double RoundsPerNanosecond();
};

/// A tree whose nodes are numbered in parent-before-child order: node 0 is the root and every
/// child's index is greater than its parent's.
struct Tree {
  /// First child index of each node, and one past its last child, in \ref children.
  std::vector<std::uint32_t> firstChild;
  std::vector<std::uint32_t> endChild;
  /// Child indices, grouped by parent.
  std::vector<std::uint32_t> children;
  /// Number of nodes in the subtree rooted at each node, itself included.
  std::vector<std::uint32_t> subtreeSize;

  [[nodiscard]] std::size_t size() const { return firstChild.size(); }
};

/// A complete tree with \p fanout children per inner node and \p depth levels below the root.
[[nodiscard]] Tree BalancedTree(std::uint32_t fanout, std::uint32_t depth);

/// An unbalanced tree in the style of the unbalanced tree search benchmark: the root has
/// \p rootChildren children, and every other node has \p children children with probability
/// \p probability, else none, drawn from a fixed-seed generator; capped at \p maxNodes nodes.
[[nodiscard]] Tree GeometricTree(std::uint32_t rootChildren, std::uint32_t children,
                                 double probability, std::uint32_t maxNodes, std::uint64_t seed);

/// A document-shaped tree of exactly \p elements nodes, with a mix of wide groups and deep
/// chains like an SVG document, from a fixed seed.
[[nodiscard]] Tree StyleTree(std::uint32_t elements, std::uint64_t seed);

/// Per-item costs in nanoseconds for the uneven workload: 99 percent at 50 ns and 1 percent at
/// 50 us, from a fixed seed.
[[nodiscard]] std::vector<float> HeavyTailedCosts(std::size_t items, std::uint64_t seed);

/// Serial Fibonacci, the reference for the fork-join workload.
[[nodiscard]] std::uint64_t SerialFib(int n);

}  // namespace donner::benchmarks
