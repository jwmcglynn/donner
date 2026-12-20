/// @file

#include "donner/svg/renderer/tests/qualification/WorkingSetDrainVerdict.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

namespace donner::svg::tests {
namespace {

using testing::Eq;

WorkingSetDrainObservation HealthyDrain() {
  return WorkingSetDrainObservation{
      .snapshotSucceeded = true,
      .wait = geode::GpuWaitResult::Complete,
      .phaseStartSerial = 1,
      .phaseEndSerial = 63,
      .submittedSerial = 64,
      .completedSerial = 64,
  };
}

TEST(WorkingSetDrainVerdictTest, CompleteHealthyDrainPasses) {
  EXPECT_THAT(EvaluateWorkingSetDrain(HealthyDrain()), Eq(WorkingSetDrainVerdict::Healthy));
}

TEST(WorkingSetDrainVerdictTest, EqualSerialsCannotHideDeviceLoss) {
  WorkingSetDrainObservation observation = HealthyDrain();
  observation.rendererLost = true;
  observation.deviceLost = true;
  EXPECT_THAT(EvaluateWorkingSetDrain(observation), Eq(WorkingSetDrainVerdict::DeviceLost));
}

TEST(WorkingSetDrainVerdictTest, FailedWaitCannotPassOnSerialCleanup) {
  for (const geode::GpuWaitResult wait :
       {geode::GpuWaitResult::TimedOut, geode::GpuWaitResult::DeviceLost}) {
    WorkingSetDrainObservation observation = HealthyDrain();
    observation.wait = wait;
    EXPECT_THAT(EvaluateWorkingSetDrain(observation), Eq(WorkingSetDrainVerdict::WaitFailed));
  }
}

TEST(WorkingSetDrainVerdictTest, BackendSnapshotAndSerialFailuresStayDistinct) {
  WorkingSetDrainObservation backend = HealthyDrain();
  backend.backendError = "backend failure";
  EXPECT_THAT(EvaluateWorkingSetDrain(backend), Eq(WorkingSetDrainVerdict::BackendError));

  WorkingSetDrainObservation snapshot = HealthyDrain();
  snapshot.snapshotSucceeded = false;
  EXPECT_THAT(EvaluateWorkingSetDrain(snapshot), Eq(WorkingSetDrainVerdict::SnapshotFailed));

  WorkingSetDrainObservation incomplete = HealthyDrain();
  incomplete.completedSerial = 63;
  EXPECT_THAT(EvaluateWorkingSetDrain(incomplete), Eq(WorkingSetDrainVerdict::SerialIncomplete));
}

TEST(WorkingSetDrainVerdictTest, ZeroSerialsCannotReportHealthyWithoutGpuActivity) {
  WorkingSetDrainObservation observation = HealthyDrain();
  observation.phaseStartSerial = 0;
  observation.phaseEndSerial = 0;
  observation.submittedSerial = 0;
  observation.completedSerial = 0;
  EXPECT_THAT(EvaluateWorkingSetDrain(observation), Eq(WorkingSetDrainVerdict::NoGpuActivity));
}

TEST(WorkingSetDrainVerdictTest, SnapshotSubmissionCannotHideIdleDrawPhase) {
  WorkingSetDrainObservation observation = HealthyDrain();
  observation.phaseStartSerial = 63;
  observation.phaseEndSerial = 63;
  observation.submittedSerial = 64;
  observation.completedSerial = 64;
  EXPECT_THAT(EvaluateWorkingSetDrain(observation),
              Eq(WorkingSetDrainVerdict::DrawPhaseDidNotSubmit));
}

}  // namespace
}  // namespace donner::svg::tests
