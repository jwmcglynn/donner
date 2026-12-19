#include "donner/svg/renderer/tests/qualification/WorkingSetDrainVerdict.h"

namespace donner::svg::tests {

WorkingSetDrainVerdict EvaluateWorkingSetDrain(const WorkingSetDrainObservation& observation) {
  if (observation.rendererLost || observation.deviceLost) {
    return WorkingSetDrainVerdict::DeviceLost;
  }
  if (observation.wait != geode::GpuWaitResult::Complete) {
    return WorkingSetDrainVerdict::WaitFailed;
  }
  if (!observation.backendError.empty()) {
    return WorkingSetDrainVerdict::BackendError;
  }
  if (!observation.snapshotSucceeded) {
    return WorkingSetDrainVerdict::SnapshotFailed;
  }
  if (observation.submittedSerial == 0 || observation.completedSerial == 0) {
    return WorkingSetDrainVerdict::NoGpuActivity;
  }
  if (observation.phaseEndSerial <= observation.phaseStartSerial) {
    return WorkingSetDrainVerdict::DrawPhaseDidNotSubmit;
  }
  if (observation.completedSerial < observation.submittedSerial) {
    return WorkingSetDrainVerdict::SerialIncomplete;
  }
  return WorkingSetDrainVerdict::Healthy;
}

std::ostream& operator<<(std::ostream& os, WorkingSetDrainVerdict verdict) {
  switch (verdict) {
    case WorkingSetDrainVerdict::Healthy: return os << "Healthy";
    case WorkingSetDrainVerdict::DeviceLost: return os << "DeviceLost";
    case WorkingSetDrainVerdict::WaitFailed: return os << "WaitFailed";
    case WorkingSetDrainVerdict::BackendError: return os << "BackendError";
    case WorkingSetDrainVerdict::SnapshotFailed: return os << "SnapshotFailed";
    case WorkingSetDrainVerdict::NoGpuActivity: return os << "NoGpuActivity";
    case WorkingSetDrainVerdict::DrawPhaseDidNotSubmit: return os << "DrawPhaseDidNotSubmit";
    case WorkingSetDrainVerdict::SerialIncomplete: return os << "SerialIncomplete";
  }
  return os << "Unknown";
}

}  // namespace donner::svg::tests
