#include "donner/benchmarks/tasks/PeerWorkloads.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <random>

namespace donner::benchmarks {
namespace {

std::atomic<double> gRoundsPerNanosecond{1.0};

/// One step of the busy body's dependency chain.
[[gnu::always_inline]] inline std::uint64_t Step(std::uint64_t value) {
  value ^= value >> 27;
  return value * 0x9e3779b97f4a7c15ULL;
}

[[gnu::noinline]] std::uint64_t Rounds(std::uint64_t value, std::uint64_t rounds) {
  for (std::uint64_t i = 0; i < rounds; ++i) {
    value = Step(value);
  }
  return value;
}

}  // namespace

void BusyBody::Calibrate() {
  using Clock = std::chrono::steady_clock;
  constexpr std::uint64_t kProbe = std::uint64_t{1} << 24;
  std::uint64_t sink = Rounds(1, kProbe);  // Warm up.
  double best = 0;
  for (int attempt = 0; attempt < 5; ++attempt) {
    const auto start = Clock::now();
    sink ^= Rounds(sink | 1, kProbe);
    const double ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
    best = std::max(best, static_cast<double>(kProbe) / std::max(ns, 1.0));
  }
  // Keep the probe observable.
  if (sink == 0) {
    best += 1e-12;
  }
  gRoundsPerNanosecond.store(best, std::memory_order_relaxed);
}

std::uint64_t BusyBody::Run(std::uint64_t seed, double nanoseconds) {
  const double rounds = nanoseconds * gRoundsPerNanosecond.load(std::memory_order_relaxed);
  return Rounds(seed | 1, static_cast<std::uint64_t>(std::max(1.0, rounds)));
}

std::uint64_t BusyBody::RunRounds(std::uint64_t seed, std::uint64_t rounds) {
  return Rounds(seed | 1, rounds);
}

double BusyBody::RoundsPerNanosecond() {
  return gRoundsPerNanosecond.load(std::memory_order_relaxed);
}

namespace {

/// Builds the child index and subtree size arrays from each node's parent, given in
/// parent-before-child order.
Tree FromParents(const std::vector<std::uint32_t>& parents) {
  const std::size_t n = parents.size();
  Tree tree;
  tree.firstChild.assign(n, 0);
  tree.endChild.assign(n, 0);
  std::vector<std::uint32_t> counts(n, 0);
  for (std::size_t i = 1; i < n; ++i) {
    ++counts[parents[i]];
  }
  std::uint32_t offset = 0;
  for (std::size_t i = 0; i < n; ++i) {
    tree.firstChild[i] = offset;
    tree.endChild[i] = offset;
    offset += counts[i];
  }
  tree.children.resize(offset);
  for (std::size_t i = 1; i < n; ++i) {
    tree.children[tree.endChild[parents[i]]++] = static_cast<std::uint32_t>(i);
  }
  tree.subtreeSize.assign(n, 1);
  for (std::size_t i = n; i-- > 1;) {
    tree.subtreeSize[parents[i]] += tree.subtreeSize[i];
  }
  return tree;
}

}  // namespace

Tree BalancedTree(std::uint32_t fanout, std::uint32_t depth) {
  std::vector<std::uint32_t> parents{0};
  std::size_t levelBegin = 0;
  for (std::uint32_t level = 0; level < depth; ++level) {
    const std::size_t levelEnd = parents.size();
    for (std::size_t parent = levelBegin; parent < levelEnd; ++parent) {
      for (std::uint32_t c = 0; c < fanout; ++c) {
        parents.push_back(static_cast<std::uint32_t>(parent));
      }
    }
    levelBegin = levelEnd;
  }
  return FromParents(parents);
}

Tree GeometricTree(std::uint32_t rootChildren, std::uint32_t children, double probability,
                   std::uint32_t maxNodes, std::uint64_t seed) {
  std::mt19937_64 random(seed);
  std::bernoulli_distribution expand(probability);
  std::vector<std::uint32_t> parents{0};
  for (std::uint32_t c = 0; c < rootChildren && parents.size() < maxNodes; ++c) {
    parents.push_back(0);
  }
  // Breadth-first expansion keeps parent-before-child numbering.
  for (std::size_t node = 1; node < parents.size() && parents.size() < maxNodes; ++node) {
    if (!expand(random)) {
      continue;
    }
    for (std::uint32_t c = 0; c < children && parents.size() < maxNodes; ++c) {
      parents.push_back(static_cast<std::uint32_t>(node));
    }
  }
  return FromParents(parents);
}

Tree StyleTree(std::uint32_t elements, std::uint64_t seed) {
  std::mt19937_64 random(seed);
  std::vector<std::uint32_t> parents{0};
  // Groups take a few to a few dozen children; one in eight children opens a deeper group.
  std::vector<std::uint32_t> open{0};
  std::uniform_int_distribution<std::uint32_t> groupSize(2, 40);
  std::uniform_int_distribution<std::uint32_t> opens(0, 7);
  while (parents.size() < elements) {
    const std::uint32_t parent = open[random() % open.size()];
    const std::uint32_t count = groupSize(random);
    for (std::uint32_t c = 0; c < count && parents.size() < elements; ++c) {
      const auto child = static_cast<std::uint32_t>(parents.size());
      parents.push_back(parent);
      if (opens(random) == 0) {
        open.push_back(child);
      }
    }
  }
  return FromParents(parents);
}

std::vector<float> HeavyTailedCosts(std::size_t items, std::uint64_t seed) {
  std::mt19937_64 random(seed);
  std::bernoulli_distribution heavy(0.01);
  std::vector<float> costs(items);
  for (float& cost : costs) {
    cost = heavy(random) ? 50'000.0F : 50.0F;
  }
  return costs;
}

std::uint64_t SerialFib(int n) {
  return n < 2 ? static_cast<std::uint64_t>(n) : SerialFib(n - 1) + SerialFib(n - 2);
}

}  // namespace donner::benchmarks
