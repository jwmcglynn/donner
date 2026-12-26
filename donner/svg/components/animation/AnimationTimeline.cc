#include "donner/svg/components/animation/AnimationTimeline.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <set>
#include <unordered_map>
#include <utility>

#include "donner/base/MathUtils.h"
#include "donner/base/StringUtils.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimationReference.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/animation/AnimationStateComponent.h"
#include "donner/svg/components/animation/AnimationTimingComponent.h"
#include "donner/svg/components/animation/SetAnimationComponent.h"
#include "donner/svg/parser/AnimationAttributeParser.h"
#include "donner/svg/parser/ClockValueParser.h"

namespace donner::svg::components {
namespace {
constexpr std::size_t kMaximumInstances = 1024;
constexpr std::size_t kMaximumTimelineIntervals = 16384;
constexpr std::size_t kMaximumDependencyUpdates = 262144;
constexpr std::size_t kMaximumDependencySteps = 262144;
constexpr double kInfinity = std::numeric_limits<double>::infinity();
using ByteRange = std::pair<std::size_t, std::size_t>;

std::size_t TimeOffsetSign(std::string_view item) {
  std::size_t sign = item.find_last_of("+-");
  while (sign != std::string_view::npos && sign > 1 &&
         (item[sign - 1] == 'e' || item[sign - 1] == 'E') && item[sign - 2] >= '0' &&
         item[sign - 2] <= '9') {
    sign = item.find_last_of("+-", sign - 1);
  }
  return sign;
}

bool ParseRepeatSpecifier(std::string_view item, AnimationTimeSpecifier& result) {
  if (!item.starts_with("repeat(") || !item.ends_with(')')) {
    return false;
  }
  const auto number = item.substr(7, item.size() - 8);
  const auto [end, error] =
      std::from_chars(number.data(), number.data() + number.size(), result.repeat);
  if (error != std::errc{} || end != number.data() + number.size() || result.repeat == 0) {
    return false;
  }
  result.kind = AnimationTimeSpecifier::Kind::Repeat;
  return true;
}

bool ExtractTimeSource(std::string_view& item, AnimationTimeSpecifier& result) {
  const std::size_t dot = item.rfind('.');
  if (dot == std::string_view::npos) {
    return true;
  }
  result.sourceId = item.substr(0, dot);
  item.remove_prefix(dot + 1);
  return !result.sourceId.empty();
}

bool AssignTimeSpecifierKind(std::string_view item, AnimationTimeSpecifier& result) {
  result.kind = AnimationTimeSpecifier::Kind::Event;
  if (!result.sourceId.empty() && item == "begin") {
    result.kind = AnimationTimeSpecifier::Kind::Begin;
  } else if (!result.sourceId.empty() && item == "end") {
    result.kind = AnimationTimeSpecifier::Kind::End;
  } else if (item.starts_with("repeat(")) {
    return ParseRepeatSpecifier(item, result);
  } else {
    if (item.empty() || item.find_first_of(" \t\r\n()+") != std::string_view::npos) {
      return false;
    }
    result.event = item;
  }
  return true;
}

std::optional<AnimationTimeSpecifier> ParseTimeSpecifier(std::string_view item,
                                                         std::size_t itemOffset,
                                                         ByteRange& sourceIdRange) {
  auto clock = parser::ClockValueParser::Parse(item);
  if (clock.hasResult()) {
    return AnimationTimeSpecifier{.offset = clock.result().seconds()};
  }
  AnimationTimeSpecifier result;
  // Only one clock parse: repeated suffix parsing makes long hostile names quadratic.
  const std::size_t sign = TimeOffsetSign(item);
  if (sign != std::string_view::npos) {
    auto offset = parser::ClockValueParser::Parse(item.substr(sign));
    if (offset.hasResult() && std::isfinite(offset.result().seconds())) {
      result.offset = offset.result().seconds();
      item = StringUtils::TrimWhitespace(item.substr(0, sign));
    }
  }
  if (item.size() > 11 && item.starts_with("accessKey(") && item.ends_with(')')) {
    result.kind = AnimationTimeSpecifier::Kind::AccessKey;
    return result;
  }
  if (!ExtractTimeSource(item, result) || !AssignTimeSpecifierKind(item, result)) {
    return std::nullopt;
  }
  sourceIdRange = {itemOffset, itemOffset + result.sourceId.size()};
  return result;
}

/// The instance times of a `begin` or `end` list.
struct InstanceTimes {
  std::vector<double> times;   ///< Finite times in order, once for each condition that gives them.
  std::size_t indefinite = 0;  ///< How many conditions give an indefinite or unresolved time.
};

/// A condition in the `begin` or `end` list of one animation that refers to another animation.
struct TimeDependency {
  std::size_t node;                   ///< The animation that has the condition.
  bool begin;                         ///< Whether the condition is in its `begin` list.
  AnimationTimeSpecifier::Kind kind;  ///< See \ref AnimationTimeSpecifier.
  double offset;                      ///< See \ref AnimationTimeSpecifier.
  unsigned repeat;                    ///< See \ref AnimationTimeSpecifier.
};

struct TimelineNode {
  Entity entity;
  std::vector<AnimationTimeSpecifier> beginSpecs;
  std::vector<AnimationTimeSpecifier> endSpecs;
  InstanceTimes begins;
  InstanceTimes ends;
  /// The intervals in order, after \ref skipped ones that end before the document begins.
  std::vector<AnimationInterval> intervals;
  /// Planned end of each interval before any restart truncation, parallel to \ref intervals.
  std::vector<double> plannedEnds;
  std::size_t skipped = 0;
  /// The earliest end time that changed since the intervals were last resolved.
  double changedEnd = kInfinity;
  std::vector<TimeDependency> dependents;
  double simpleDuration = 0;
  /// Whether an interval may begin after every known end, because there is no `end` or an event
  /// could still supply one.
  bool openEnded = true;
  bool inCycle = false;     ///< Whether it is in a dependency cycle, or between two of them.
  bool afterCycle = false;  ///< Whether it is in a dependency cycle, or depends on one.
  /// Whether one of its `end` conditions refers to an animation in or after a dependency cycle.
  bool endAfterCycle = false;
  /// How often an interval was removed or extended again without progress in time.
  std::size_t withdrawals = 0;
  double lastWithdrawal = -kInfinity;  ///< The latest change that removed or extended an interval.
  double resolvedUntil = -kInfinity;   ///< Begin times up to this one have been considered.
  double earliestBegin = -kInfinity;   ///< Begin times before this one are ignored.
  double next = kInfinity;             ///< When the intervals must be resolved again.
};

using NodeIndices = std::unordered_map<Entity, std::size_t>;

std::optional<std::size_t> SourceIndex(Registry& registry, const NodeIndices& indices,
                                       const AnimationTimeSpecifier& specifier,
                                       AnimationResourceBudget& budget) {
  if (specifier.kind == AnimationTimeSpecifier::Kind::Event || specifier.sourceId.empty()) {
    return std::nullopt;
  }
  const Entity entity = FindAnimationReference(registry, specifier.sourceId, budget);
  const auto it = indices.find(entity);
  return it == indices.end() ? std::nullopt : std::optional(it->second);
}

/// Whether \p spec is resolved by an event, which can happen at any later time.
bool IsEventCondition(const AnimationTimeSpecifier& spec) {
  return spec.kind == AnimationTimeSpecifier::Kind::Event ||
         spec.kind == AnimationTimeSpecifier::Kind::Repeat ||
         spec.kind == AnimationTimeSpecifier::Kind::AccessKey;
}

/// See \ref TimelineNode::openEnded.
bool IsOpenEnded(const std::vector<AnimationTimeSpecifier>& ends) {
  return ends.empty() || std::ranges::any_of(ends, IsEventCondition);
}

/// Adds the time of \p spec, which depends on no animation. A dependency on something that is not
/// an animation counts as "indefinite".
void AppendIndependentInstance(InstanceTimes& instances, const AnimationTimeSpecifier& spec) {
  if (IsEventCondition(spec)) {
    return;
  }
  if (spec.kind != AnimationTimeSpecifier::Kind::Offset || !std::isfinite(spec.offset)) {
    ++instances.indefinite;
    return;
  }
  instances.times.push_back(spec.offset);
}

/// The time that \p dependency gives for one \p interval of the animation it depends on, or
/// \c std::nullopt if that interval does not repeat often enough.
std::optional<double> DependentTime(const TimeDependency& dependency, double simpleDuration,
                                    const AnimationInterval& interval, double plannedEnd) {
  if (dependency.kind == AnimationTimeSpecifier::Kind::End) {
    const double plannedTime = plannedEnd + dependency.offset;
    // If a restart cut this interval short at `interval.end`, do not move a dependent time that
    // was already in the past when the restart occurred.
    const double base =
        (plannedEnd > interval.end && plannedTime <= interval.end) ? plannedEnd : interval.end;
    return base + dependency.offset;
  }
  if (dependency.kind != AnimationTimeSpecifier::Kind::Repeat) {
    return interval.begin + dependency.offset;
  }
  const double time = interval.begin + simpleDuration * dependency.repeat;
  const double repeatEnd = std::min(interval.end, interval.begin + interval.repeatDuration);
  if (!(time < repeatEnd) || simpleDuration <= 0) {
    return std::nullopt;
  }
  return time + dependency.offset;
}

double NaturalDuration(const AnimationTimingComponent& timing, double simple) {
  double duration = simple;
  if (timing.repeatCount || timing.repeatDur) {
    duration = timing.repeatCount ? simple * *timing.repeatCount : kInfinity;
    if (timing.repeatDur) {
      duration = std::min(duration, timing.repeatDur->seconds());
    }
  }
  return std::max(0.0, duration);
}

/// Applies `min` and `max` to an active duration.
double ConstrainDuration(const AnimationTimingComponent& timing, double duration) {
  const double minimum = timing.min ? std::max(0.0, timing.min->seconds()) : 0.0;
  const double maximum = timing.max ? std::max(0.0, timing.max->seconds()) : kInfinity;
  return minimum <= maximum ? std::clamp(duration, minimum, maximum) : duration;
}

/// The first of \p ends for an interval at \p begin, which follows the intervals in \p previous. An
/// end that already ended the last of those is skipped.
std::optional<double> SelectEnd(const std::vector<double>& ends, double begin,
                                const std::vector<AnimationInterval>& previous) {
  auto end = std::lower_bound(ends.begin(), ends.end(), begin);
  if (end != ends.end() && *end == begin && !previous.empty() && previous.back().end == begin) {
    end = std::upper_bound(end, ends.end(), begin);
  }
  return end == ends.end() ? std::nullopt : std::optional(*end);
}

/// Fills the instance lists of \p nodes with the times that are known from the start, and connects
/// the conditions that depend on another animation. @return False if a lookup exceeds \p budget.
bool ConnectNodes(Registry& registry, const NodeIndices& indices, std::vector<TimelineNode>& nodes,
                  AnimationResourceBudget& budget) {
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    TimelineNode& node = nodes[i];
    const auto& state = registry.get<AnimationStateComponent>(node.entity);
    node.begins.times = state.eventBeginTimes;
    node.ends.times = state.eventEndTimes;
    for (const bool begin : {true, false}) {
      InstanceTimes& instances = begin ? node.begins : node.ends;
      for (const auto& spec : begin ? node.beginSpecs : node.endSpecs) {
        const auto source = SourceIndex(registry, indices, spec, budget);
        if (budget.rejected()) {
          return false;
        }
        if (source) {
          nodes[*source].dependents.push_back({i, begin, spec.kind, spec.offset, spec.repeat});
        } else {
          AppendIndependentInstance(instances, spec);
        }
      }
      donner::CompactSort(instances.times.begin(), instances.times.end());
    }
  }
  return true;
}

bool InitializeNodes(Registry& registry, std::span<const Entity> animations,
                     std::vector<TimelineNode>& nodes, NodeIndices& indices,
                     AnimationResourceBudget& budget) {
  std::size_t bytes = 0;
  for (Entity entity : animations) {
    const auto& timing = registry.get<AnimationTimingComponent>(entity);
    bytes += timing.beginValue ? timing.beginValue->size() : 0;
    bytes += timing.endValue ? timing.endValue->size() : 0;
    if (bytes > AnimationResourceBudget::kMaximumSourceBytes) {
      return false;
    }
    auto begins = ParseAnimationTimeList(timing.beginValue.value_or("0s"));
    auto ends = ParseAnimationTimeList(timing.endValue.value_or(""));
    if (!begins || !ends) {
      return false;
    }
    const double simple =
        timing.dur && timing.dur->seconds() > 0.0 ? timing.dur->seconds() : kInfinity;
    indices.emplace(entity, nodes.size());
    const bool openEnded = IsOpenEnded(*ends);
    nodes.push_back({.entity = entity,
                     .beginSpecs = std::move(*begins),
                     .endSpecs = std::move(*ends),
                     .simpleDuration = simple,
                     .openEnded = openEnded});
  }
  return ConnectNodes(registry, indices, nodes, budget);
}

/// Whether an interval of \p before is missing or ends later in \p after. Intervals that are only
/// added or cut short make progress.
bool WithdrawsInterval(std::span<const AnimationInterval> before,
                       std::span<const AnimationInterval> after) {
  return !std::ranges::all_of(before, [&after](const AnimationInterval& interval) {
    const auto it = std::ranges::lower_bound(after, interval.begin, {}, &AnimationInterval::begin);
    return it != after.end() && it->begin == interval.begin && it->end <= interval.end;
  });
}

/**
 * Resolves the intervals of all animations in time order, starting from the times that depend on no
 * other animation.
 *
 * A dependency cycle can repeat forever, so its intervals are resolved only as far as they are
 * needed. After that, each animation resolves one more interval, and then ignores further changes,
 * as SMIL does when a change reaches an animation for the second time.
 * See https://www.w3.org/TR/SMIL3/smil-timing.html#Timing-BeginEnd-Cycles
 */
class TimelineResolver {
public:
  /// @param until Time up to which the intervals in a cycle are needed.
  TimelineResolver(Registry& registry, std::vector<TimelineNode>& nodes, double until)
      : registry_(registry),
        nodes_(nodes),
        until_(until),
        // Without a cycle, a node changes at most once per animation. In a cycle that repeats, each
        // lap can withdraw an interval, but at a later time than the lap before, until no more laps
        // are needed. A node that withdraws intervals more often than that is in a contradictory
        // cycle, and stops notifying its dependents.
        maximumWithdrawals_(nodes.empty() ? 0 : 2 * nodes.size() - 1) {}

  /// @return False if the timeline exceeds a limit.
  bool resolve() {
    markCycles();
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
      if (!nodes_[i].begins.times.empty()) {
        queue(i, nodes_[i].begins.times.front());
      }
    }
    std::size_t updates = 0;
    while (!queue_.empty()) {
      const auto [time, index] = *queue_.begin();
      queue_.erase(queue_.begin());
      nodes_[index].next = kInfinity;
      if (++updates > kMaximumDependencyUpdates || !update(index, time)) {
        return false;
      }
    }
    return true;
  }

  /// The next begin of \p node after \p time that has no end yet, but can get one from a later lap
  /// of a cycle.
  static std::optional<double> beginWithoutEnd(const TimelineNode& node, AnimationRestart restart,
                                               double time) {
    if (!node.endAfterCycle || isOpenEnded(node)) {
      return std::nullopt;
    }
    const auto& begins = node.begins.times;
    const double first =
        std::max({node.ends.times.back(), node.earliestBegin, nextBeginLimit(node, restart)});
    const auto it = first > time ? std::lower_bound(begins.begin(), begins.end(), first)
                                 : std::upper_bound(begins.begin(), begins.end(), time);
    return it != begins.end() ? std::optional(*it) : std::nullopt;
  }

private:
  using NodeLinks = std::vector<std::vector<std::size_t>>;

  /// The nodes that a cycle reaches through \p next, including those in it: the ones left after
  /// removing, again and again, every node without a link in \p previous.
  static std::vector<bool> reachedFromCycle(const NodeLinks& next, const NodeLinks& previous) {
    std::vector<std::size_t> remaining(previous.size());
    std::vector<std::size_t> removed;
    for (std::size_t i = 0; i < previous.size(); ++i) {
      remaining[i] = previous[i].size();
      if (remaining[i] == 0) {
        removed.push_back(i);
      }
    }
    std::vector<bool> result(previous.size(), true);
    while (!removed.empty()) {
      const std::size_t node = removed.back();
      removed.pop_back();
      result[node] = false;
      for (const std::size_t other : next[node]) {
        if (--remaining[other] == 0) {
          removed.push_back(other);
        }
      }
    }
    return result;
  }

  /// Marks the nodes in cycles and after them. An offset can place a time before the interval that
  /// it depends on, so the intervals in a cycle are needed for that much longer.
  void markCycles() {
    NodeLinks dependents(nodes_.size());
    NodeLinks sources(nodes_.size());
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
      for (const TimeDependency& dependency : nodes_[i].dependents) {
        dependents[i].push_back(dependency.node);
        sources[dependency.node].push_back(i);
      }
    }
    const std::vector<bool> afterCycle = reachedFromCycle(dependents, sources);
    const std::vector<bool> beforeCycle = reachedFromCycle(sources, dependents);
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
      TimelineNode& node = nodes_[i];
      node.afterCycle = afterCycle[i];
      node.inCycle = afterCycle[i] && beforeCycle[i];
      if (node.afterCycle) {
        for (const TimeDependency& dependency : node.dependents) {
          nodes_[dependency.node].endAfterCycle |= !dependency.begin;
          until_ += std::max(0.0, -dependency.offset);
        }
      }
    }
  }

  void queue(std::size_t index, double time) {
    double& next = nodes_[index].next;
    if (time < next) {
      queue_.erase({next, index});
      next = time;
      queue_.emplace(time, index);
    }
  }

  /// Whether \p node, in or after a cycle, already has the last interval that is needed, and a
  /// change at \p time comes after it begins.
  bool isBeyondEnd(const TimelineNode& node, double time) const {
    return node.afterCycle && node.intervals.size() > node.skipped &&
           node.intervals.back().begin > until_ && time > node.intervals.back().begin;
  }

  /// Whether \p node is in or after a contradictory cycle and notifies its dependents no longer.
  bool isStopped(const TimelineNode& node) const {
    return node.afterCycle && node.withdrawals >= maximumWithdrawals_;
  }

  /// The number of intervals of \p node that a change at \p time does not affect: those that end
  /// before it, as long as there is an end for them.
  static std::size_t countUnaffected(const TimelineNode& node, double time, bool openEnded) {
    const auto& intervals = node.intervals;
    std::size_t count = intervals.size();
    while (count > 0 && (intervals[count - 1].end >= time ||
                         (!openEnded && intervals[count - 1].begin > node.ends.times.back()))) {
      --count;
    }
    // A begin can cut the first interval short, but only its end decides whether it is skipped.
    if (count > node.skipped && node.changedEnd <= 0 &&
        node.changedEnd >= intervals[node.skipped].begin) {
      return node.skipped;
    }
    return count;
  }

  /// Counts a withdrawal at \p time. The next lap that is needed starts a new count.
  void countWithdrawal(TimelineNode& node, double time) const {
    const bool nextLap = time > node.lastWithdrawal && time <= until_;
    node.withdrawals = nextLap ? 1 : node.withdrawals + 1;
    node.lastWithdrawal = std::max(node.lastWithdrawal, time);
  }

  /// Resolves the intervals of one node again after a change of its instance times at \p time.
  bool update(std::size_t index, double time) {
    TimelineNode& node = nodes_[index];
    if (isStopped(node)) {
      return true;
    }
    const bool beyondEnd = isBeyondEnd(node, time);
    auto& intervals = node.intervals;
    const bool openEnded = isOpenEnded(node);
    const std::size_t kept = countUnaffected(node, time, openEnded);
    node.changedEnd = kInfinity;
    const std::size_t oldSize = intervals.size();
    const std::size_t diffStart = std::max(kept, node.skipped);
    const std::vector<AnimationInterval> before(intervals.begin() + diffStart, intervals.end());
    const std::vector<double> beforePlannedEnds(node.plannedEnds.begin() + diffStart,
                                                node.plannedEnds.end());
    intervals.resize(kept);
    node.plannedEnds.resize(kept);
    node.skipped = std::min(node.skipped, kept);
    if (!beyondEnd) {
      node.resolvedUntil = std::max(node.resolvedUntil, time);
    }
    if (!appendIntervals(index, openEnded)) {
      return false;
    }
    totalIntervals_ = totalIntervals_ - oldSize + intervals.size();
    if (totalIntervals_ > kMaximumTimelineIntervals) {
      return false;
    }
    if (node.inCycle && node.earliestBegin == -kInfinity && intervals.size() > node.skipped) {
      node.earliestBegin = intervals[node.skipped].begin;
    }
    const std::size_t afterStart = std::max(kept, node.skipped);
    const std::vector<AnimationInterval> after(intervals.begin() + afterStart, intervals.end());
    const std::vector<double> afterPlannedEnds(node.plannedEnds.begin() + afterStart,
                                               node.plannedEnds.end());
    if (WithdrawsInterval(before, after)) {
      countWithdrawal(node, time);
    }
    return isStopped(node) ||
           notifyDependents(index, before, beforePlannedEnds, after, afterPlannedEnds);
  }

  static bool isOpenEnded(const TimelineNode& node) {
    return node.openEnded || node.ends.indefinite > 0 || node.ends.times.empty();
  }

  /// Appends the interval of \p node that begins at \p begin, and cuts the one before it short.
  /// @return False if no end is left for this begin, and so none for later ones.
  static bool appendInterval(TimelineNode& node, const AnimationTimingComponent& timing,
                             double begin, bool openEnded) {
    auto& intervals = node.intervals;
    if (!intervals.empty()) {
      intervals.back().end = std::min(intervals.back().end, begin);
    }
    const double natural = NaturalDuration(timing, node.simpleDuration);
    double duration = natural;
    if (const std::optional<double> end = SelectEnd(node.ends.times, begin, intervals)) {
      duration = std::min(duration, *end - begin);
    } else if (!openEnded) {
      return false;
    }
    const double end = begin + ConstrainDuration(timing, duration);
    if (node.skipped == intervals.size() && begin < 0 && end <= 0) {
      ++node.skipped;
    }
    intervals.push_back({begin, end, natural});
    node.plannedEnds.push_back(end);
    return true;
  }

  /// The first time at which another interval of \p node may begin.
  static double nextBeginLimit(const TimelineNode& node, AnimationRestart restart) {
    if (node.intervals.empty()) {
      return -kInfinity;
    }
    const double previousEnd = node.intervals.back().end;
    if (node.skipped == node.intervals.size()) {
      return previousEnd;
    }
    if (restart == AnimationRestart::Always) {
      return -kInfinity;
    }
    return restart == AnimationRestart::Never ? kInfinity : previousEnd;
  }

  /// Appends the intervals of a node that begin up to its `resolvedUntil`, and queues the next one.
  bool appendIntervals(std::size_t index, bool openEnded) {
    TimelineNode& node = nodes_[index];
    const auto& timing = registry_.get<AnimationTimingComponent>(node.entity);
    const auto& begins = node.begins.times;
    const auto& intervals = node.intervals;
    auto it = intervals.empty()
                  ? std::lower_bound(begins.begin(), begins.end(), node.earliestBegin)
                  : std::upper_bound(begins.begin(), begins.end(), intervals.back().begin);
    while (it != begins.end()) {
      if (++steps_ > kMaximumDependencySteps) {
        return false;
      }
      const double begin = *it;
      if (const double limit = nextBeginLimit(node, timing.restart); begin < limit) {
        it = std::lower_bound(it, begins.end(), limit);
        continue;
      }
      if (begin > node.resolvedUntil) {
        if (!isBeyondEnd(node, begin)) {
          queue(index, begin);
        }
        break;
      }
      if (!appendInterval(node, timing, begin, openEnded)) {
        break;
      }
      it = std::upper_bound(it, begins.end(), begin);
    }
    return true;
  }

  /// Tells the dependents of a node that its last intervals changed from \p before to \p after.
  bool notifyDependents(std::size_t index, std::span<const AnimationInterval> before,
                        std::span<const double> beforePlannedEnds,
                        std::span<const AnimationInterval> after,
                        std::span<const double> afterPlannedEnds) {
    std::size_t firstDiff = 0;
    const std::size_t common = std::min(before.size(), after.size());
    while (firstDiff < common && before[firstDiff] == after[firstDiff] &&
           beforePlannedEnds[firstDiff] == afterPlannedEnds[firstDiff]) {
      ++firstDiff;
    }
    before = before.subspan(firstDiff);
    beforePlannedEnds = beforePlannedEnds.subspan(firstDiff);
    after = after.subspan(firstDiff);
    afterPlannedEnds = afterPlannedEnds.subspan(firstDiff);
    const TimelineNode& node = nodes_[index];
    for (const TimeDependency& dependency : node.dependents) {
      for (std::size_t i = 0; i < std::max(before.size(), after.size()); ++i) {
        const auto oldTime = i < before.size()
                                 ? dependentTime(node, dependency, before[i], beforePlannedEnds[i])
                                 : std::nullopt;
        const auto newTime = i < after.size()
                                 ? dependentTime(node, dependency, after[i], afterPlannedEnds[i])
                                 : std::nullopt;
        if (++steps_ > kMaximumDependencySteps ||
            !replaceInstance(node, dependency, oldTime, newTime)) {
          return false;
        }
      }
    }
    return true;
  }

  /// Replaces the instance time that an interval of \p node gave to a dependent.
  bool replaceInstance(const TimelineNode& node, const TimeDependency& dependency,
                       std::optional<double> oldTime, std::optional<double> newTime) {
    if (oldTime == newTime) {
      return true;
    }
    // A cycle that runs backwards ends when it reaches an animation again. Only a condition
    // outside the cycle can move the first begin to an earlier time.
    TimelineNode& dependent = nodes_[dependency.node];
    if (newTime && dependency.begin && !node.inCycle) {
      dependent.earliestBegin = std::min(dependent.earliestBegin, *newTime);
    }
    return (!newTime || addInstance(dependency, *newTime)) &&
           (!oldTime || removeInstance(dependency, *oldTime));
  }

  /// In a cycle, an interval that is over when the document begins affects no other animation
  /// of the cycle.
  std::optional<double> dependentTime(const TimelineNode& node, const TimeDependency& dependency,
                                      const AnimationInterval& interval, double plannedEnd) const {
    if (node.inCycle && nodes_[dependency.node].inCycle && interval.begin < 0 &&
        interval.end <= 0) {
      return std::nullopt;
    }
    return DependentTime(dependency, node.simpleDuration, interval, plannedEnd);
  }

  InstanceTimes& instancesOf(const TimeDependency& dependency) {
    TimelineNode& node = nodes_[dependency.node];
    return dependency.begin ? node.begins : node.ends;
  }

  bool addInstance(const TimeDependency& dependency, double time) {
    InstanceTimes& instances = instancesOf(dependency);
    if (!std::isfinite(time)) {
      ++instances.indefinite;
      queueIndefiniteChange(dependency);
      return true;
    }
    auto& times = instances.times;
    const auto pos = std::lower_bound(times.begin(), times.end(), time);
    if (times.size() >= kMaximumTimelineIntervals || !countMoves(times.end() - pos)) {
      return false;
    }
    if (pos == times.end() || *pos != time) {
      queueChange(dependency, time);
    }
    times.insert(pos, time);
    return true;
  }

  bool removeInstance(const TimeDependency& dependency, double time) {
    InstanceTimes& instances = instancesOf(dependency);
    if (!std::isfinite(time)) {
      --instances.indefinite;
      queueIndefiniteChange(dependency);
      return true;
    }
    auto& times = instances.times;
    const auto existing = std::lower_bound(times.begin(), times.end(), time);
    if (existing == times.end() || *existing != time) {
      return true;
    }
    const auto pos = times.erase(existing);
    if (pos == times.end() || *pos != time) {
      queueChange(dependency, time);
    }
    return countMoves(times.end() - pos);
  }

  void queueChange(const TimeDependency& dependency, double time) {
    if (!dependency.begin) {
      double& changedEnd = nodes_[dependency.node].changedEnd;
      changedEnd = std::min(changedEnd, time);
    }
    queue(dependency.node, time);
  }

  /// An indefinite end only matters to intervals that begin after every other end.
  void queueIndefiniteChange(const TimeDependency& dependency) {
    const auto& times = nodes_[dependency.node].ends.times;
    if (!dependency.begin && !times.empty()) {
      queue(dependency.node, times.back());
    }
  }

  bool countMoves(std::ptrdiff_t moved) {
    steps_ += static_cast<std::size_t>(moved) / 256;
    return steps_ <= kMaximumDependencySteps;
  }

  Registry& registry_;
  std::vector<TimelineNode>& nodes_;
  double until_;
  std::size_t maximumWithdrawals_;
  std::set<std::pair<double, std::size_t>> queue_;  ///< Nodes to resolve again, by time.
  std::size_t steps_ = 0;
  std::size_t totalIntervals_ = 0;
};

void SelectInterval(AnimationStateComponent& state, TimelineNode& node, double time) {
  state.phase = AnimationPhase::Before;
  state.simpleDuration = node.simpleDuration;
  state.intervals = std::move(node.intervals);
  state.intervals.erase(state.intervals.begin(), state.intervals.begin() + node.skipped);
  for (const auto& interval : state.intervals) {
    if (interval.begin > time) {
      break;
    }
    state.beginTime = interval.begin;
    state.activeDuration = interval.end - interval.begin;
    state.repeatDuration = interval.repeatDuration;
    state.phase = time < interval.end ? AnimationPhase::Active : AnimationPhase::After;
  }
}

}  // namespace

std::optional<std::vector<AnimationTimeSpecifier>> ParseAnimationTimeList(
    std::string_view value, std::vector<AnimationTimeSourceReference>* references) {
  if (references != nullptr) {
    references->clear();
  }
  if (value.size() > AnimationResourceBudget::kMaximumSourceBytes) {
    return std::nullopt;
  }
  std::vector<AnimationTimeSpecifier> result;
  std::size_t count = 0;
  std::size_t valueOffset = 0;
  while (!value.empty()) {
    if (++count > kMaximumInstances) {
      if (references != nullptr) {
        references->clear();
      }
      return std::nullopt;
    }
    const auto separator = value.find(';');
    const std::string_view item = value.substr(0, separator);
    const std::string_view trimmed = StringUtils::TrimWhitespace(item);
    const std::size_t itemOffset =
        valueOffset + static_cast<std::size_t>(trimmed.data() - item.data());
    ByteRange sourceIdRange;
    if (auto spec = ParseTimeSpecifier(trimmed, itemOffset, sourceIdRange)) {
      if (references != nullptr && !spec->sourceId.empty()) {
        references->push_back({spec->sourceId, sourceIdRange.first, sourceIdRange.second});
      }
      result.push_back(std::move(*spec));
    }
    if (separator == std::string_view::npos) {
      break;
    }
    valueOffset += separator + 1;
    value.remove_prefix(separator + 1);
  }
  return result;
}

bool InsertAnimationInstance(std::vector<double>& times, double time) {
  if (!std::isfinite(time) || times.size() >= kMaximumInstances) {
    return false;
  }
  const auto pos = std::lower_bound(times.begin(), times.end(), time);
  if (pos != times.end() && *pos == time) {
    return false;
  }
  times.insert(pos, time);
  return true;
}

bool ResolveAnimationTimeline(Registry& registry, std::span<const Entity> animations, double time,
                              std::optional<double> until) {
  AnimationResourceBudget budget;
  return ResolveAnimationTimeline(registry, animations, time, budget, until);
}

bool ResolveAnimationTimeline(Registry& registry, std::span<const Entity> animations, double time,
                              AnimationResourceBudget& budget, std::optional<double> until) {
  if (animations.size() > AnimationResourceBudget::kMaximumAnimations ||
      !parser::RefreshAnimationAttributes(registry, animations)) {
    return false;
  }
  for (Entity entity : animations) {
    auto& state = registry.get_or_emplace<AnimationStateComponent>(entity);
    state.phase = AnimationPhase::Before;
    state.intervals.clear();
  }
  if (!std::isfinite(time) || animations.size() > AnimationResourceBudget::kMaximumAnimations) {
    return false;
  }
  std::vector<TimelineNode> nodes;
  NodeIndices indices;
  if (!InitializeNodes(registry, animations, nodes, indices, budget)) {
    return false;
  }
  if (!TimelineResolver(registry, nodes, std::max(time, until.value_or(time))).resolve()) {
    return false;
  }
  for (auto& node : nodes) {
    auto& state = registry.get<AnimationStateComponent>(node.entity);
    const auto restart = registry.get<AnimationTimingComponent>(node.entity).restart;
    state.beginWithoutEnd = TimelineResolver::beginWithoutEnd(node, restart, time);
    SelectInterval(state, node, time);
  }
  return true;
}

}  // namespace donner::svg::components
