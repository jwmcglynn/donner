#pragma once
/// @file
/// Opt-in browser fixture that arranges a real GPU request during an application-owner wait.

#include <cstddef>
#include <cstdint>
#include <memory>

namespace donner::gpu::browser {
class BrowserDevice;
}

namespace donner::editor::wasm {
struct OwnerWaitProbeResult {
  uint64_t completedSerial;
  double realWaitSliceMs;
  bool producerIsGpuOwner;
  double joinElapsedMs;
};

/// The caller must hold no document access or canvas frame and supply live device ownership.
/// The two-second loop deadline cannot preempt callbacks or finite nonwaiting SDK code.
/// SDK blocking futex slices share that deadline, including post-exit join synchronization.
/// A failed probe retains
/// one bounded shared request until module teardown; successful return requires producer joining.
OwnerWaitProbeResult ExerciseGpuOwnerLibcWaitForTesting(
    const std::shared_ptr<gpu::browser::BrowserDevice>& device);

/// Progress of the owner dispatch probe, read from any thread.
struct OwnerDispatchProbeProgress {
  uint32_t completed;  ///< Round trips the current or last run finished.
  bool running;        ///< True until the producer has released the device.
};

/// Starts a detached producer pthread that makes @p count real completion-query round trips to the
/// GPU owner, one at a time, and returns at once. The owner serves them from its event loop, so a
/// count above the owner's inline epoch budget (32 calls) cannot finish without a budget-renewing
/// owner pulse. The caller keeps the module alive until the run stops running.
/// @param device Live device ownership the producer holds until it finishes.
/// @param count Round trips to make; must be positive.
/// @return False when a previous run is still running or the producer cannot start.
bool StartGpuOwnerDispatchProbeForTesting(
    const std::shared_ptr<gpu::browser::BrowserDevice>& device, uint32_t count);

/// @return The dispatch probe's progress.
OwnerDispatchProbeProgress ReadGpuOwnerDispatchProbeForTesting();

/// Result of one nonblocking completion-progress request from a detached client.
struct OwnerCompletionProgressProbeResult {
  bool running;                 ///< Whether the detached client still owns the device.
  bool clientReturned;          ///< Whether production polling returned on the client.
  std::uint64_t deviceId;       ///< Logical device used for submission, polling, and retirement.
  std::uint32_t logicalDevice;  ///< Browser library handle of the same logical device.
  std::uint64_t submitted;      ///< Real submission serial created for the pending control.
  std::uint64_t completed;      ///< Most recent published completion observed by an owner poll.
  std::size_t pendingBefore;    ///< Pending destroys before the controlled submission.
  std::size_t pendingAfter;     ///< Pending destroys at the latest owner observation.
  std::size_t pendingForSubmission;     ///< Pending destroys tied to \ref submitted.
  std::uint32_t synchronousDispatches;  ///< Client synchronous owner dispatches during the poll.
  std::uint32_t progressRequests;       ///< Nonblocking requests from this client poll only.
};

/// Starts a detached client that polls as production does until one progress request is accepted
/// or the submitted work completes, for at most ten seconds, and returns immediately. With nothing
/// pending it polls once.
/// @param ownerDevice Live owner device whose physical browser queue the probe device shares.
/// @param submitPendingWork Whether to submit real work and retire its target before polling.
/// @return False while an earlier completion-progress probe is still running.
bool StartGpuOwnerCompletionProgressProbeForTesting(
    const std::shared_ptr<gpu::browser::BrowserDevice>& ownerDevice, bool submitPendingWork);

/// Poll the probe's device on its owner, updating completion and retirement state.
/// @return False while the client still uses the device or no probe exists.
bool PollGpuOwnerCompletionProgressProbeForTesting();

/// Drop owner-held probe state after the client returns; a running probe remains retained.
void ClearGpuOwnerCompletionProgressProbeForTesting();

/// @return Current or last completion-progress probe result.
OwnerCompletionProgressProbeResult ReadGpuOwnerCompletionProgressProbeForTesting();
}  // namespace donner::editor::wasm
