#pragma once
/// @file

#include <cstdint>
#include <ostream>
#include <string>

#include "donner/svg/renderer/geode/GeodeGpuWait.h"

namespace donner::svg::tests {

/// Evidence collected after a manual GPU working-set workload drains.
struct WorkingSetDrainObservation {
  bool snapshotSucceeded = false;                                ///< The target remained readable.
  geode::GpuWaitResult wait = geode::GpuWaitResult::DeviceLost;  ///< Queue drain result.
  std::uint64_t phaseStartSerial = 0;  ///< Accepted serial before the draw phase.
  std::uint64_t phaseEndSerial = 0;    ///< Accepted serial after the draw phase.
  std::uint64_t submittedSerial = 0;   ///< Highest accepted runtime serial after snapshot.
  std::uint64_t completedSerial = 0;   ///< Highest retirement-safe runtime serial.
  bool rendererLost = false;           ///< Renderer sticky loss state.
  bool deviceLost = false;             ///< Device sticky loss state.
  std::string backendError;            ///< First retained backend error before completion polling.
  std::string postCleanupProgress;     ///< Bounded queue evidence after completion polling.
};

/// Truthful outcome of one manual working-set drain.
enum class WorkingSetDrainVerdict : std::uint8_t {
  Healthy,
  DeviceLost,
  WaitFailed,
  BackendError,
  SnapshotFailed,
  NoGpuActivity,
  DrawPhaseDidNotSubmit,
  SerialIncomplete,
};

/// Evaluate \p observation without treating loss retirement as successful execution.
WorkingSetDrainVerdict EvaluateWorkingSetDrain(const WorkingSetDrainObservation& observation);

/// Ostream output operator. @param os Output stream. @param verdict Verdict to print.
std::ostream& operator<<(std::ostream& os, WorkingSetDrainVerdict verdict);

}  // namespace donner::svg::tests
