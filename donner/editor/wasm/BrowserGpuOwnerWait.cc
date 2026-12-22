#include "donner/editor/wasm/BrowserGpuOwnerWait.h"

#include <emscripten/emscripten.h>
#include <emscripten/threading.h>
#include <pthread.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <limits>

#include "donner/base/FatalAbort.h"
#include "donner/gpu/CommandEncoder.h"
#include "donner/gpu/Device.h"
#include "donner/gpu/browser/BrowserDevice.h"
#include "donner/gpu/browser/BrowserGpuOwner.h"
#include "donner/gpu/browser/EmscriptenBrowserBridge.h"

extern "C" int __real_emscripten_futex_wait(volatile void* address, uint32_t value,
                                            double maximumWaitMs);

namespace {

struct OwnerWaitProbe {
  std::atomic<uint32_t> sliceReturned{0};
  std::atomic<uint32_t> complete{0};
  double sliceMs = 0.0;
  double ownerDeadline = 0.0;
  uint64_t serial = 0;
  bool producerIsGpuOwner = false;
  std::shared_ptr<donner::gpu::browser::BrowserDevice> device;
};

// Only the owner accesses this anchor. Retain it on failure even if abort throws in JavaScript;
// a producer still using the request/device must not depend on the owner's stack surviving.
std::shared_ptr<OwnerWaitProbe> gOwnerWaitProbe;

void CheckOwnerProbeDeadline() {
  if (gOwnerWaitProbe && emscripten_get_now() >= gOwnerWaitProbe->ownerDeadline) {
    donner::FatalAbort("owner-wait-probe.owner-deadline",
                       {{"sliceReturned", gOwnerWaitProbe->sliceReturned.load()},
                        {"complete", gOwnerWaitProbe->complete.load()}});
  }
}

bool IsOwnerProbeSlice(volatile void* address) {
  return gOwnerWaitProbe && address == &gOwnerWaitProbe->complete &&
         !gOwnerWaitProbe->sliceReturned.load(std::memory_order_acquire);
}

void RecordOwnerProbeSlice(bool probeSlice, int result, double startedMs) {
  if (!probeSlice || result != -ETIMEDOUT) {
    return;
  }
  gOwnerWaitProbe->sliceMs = emscripten_get_now() - startedMs;
  if (gOwnerWaitProbe->sliceMs > 0.0) {
    gOwnerWaitProbe->sliceReturned.store(1, std::memory_order_release);
    emscripten_futex_wake(&gOwnerWaitProbe->sliceReturned, 1);
  }
}

/// Wait on the original futex while servicing the application pthread's GPU queue.
/// @param address Futex address. @param value Expected value. @param maximumWaitMs Caller budget.
int WaitWithGpuProgress(volatile void* address, uint32_t value, double maximumWaitMs) {
  const double deadline = maximumWaitMs > 0.0 ? emscripten_get_now() + maximumWaitMs
                                              : std::numeric_limits<double>::infinity();
  // Match the runtime thread's one-millisecond slices; idle browser event loops do not enter here.
  constexpr double kWaitSliceMs = 1.0;
  while (true) {
    CheckOwnerProbeDeadline();
    if (emscripten_get_now() >= deadline) {
      return __real_emscripten_futex_wait(address, value, 0.0);
    }
    donner::gpu::browser::ProcessBrowserGpuOwnerWait();
    CheckOwnerProbeDeadline();
    const double remaining = std::max(0.0, deadline - emscripten_get_now());
    const bool probeSlice = IsOwnerProbeSlice(address);
    const double probeStartedMs = probeSlice ? emscripten_get_now() : 0.0;
    const int result =
        __real_emscripten_futex_wait(address, value, std::min(remaining, kWaitSliceMs));
    CheckOwnerProbeDeadline();
    RecordOwnerProbeSlice(probeSlice, result, probeStartedMs);
    if (result != -ETIMEDOUT || emscripten_get_now() >= deadline) {
      return result;
    }
  }
}

}  // namespace

/// The editor-only link wraps libc futex waits. Other threads retain the runtime's behavior.
/// @param address Futex address. @param value Expected value. @param maximumWaitMs Caller budget.
extern "C" int __wrap_emscripten_futex_wait(volatile void* address, uint32_t value,
                                            double maximumWaitMs) {
  if (!donner::gpu::browser::IsBrowserGpuOwnerThread() || maximumWaitMs == 0.0 ||
      std::isnan(maximumWaitMs)) {
    return __real_emscripten_futex_wait(address, value, maximumWaitMs);
  }
  return WaitWithGpuProgress(address, value, maximumWaitMs);
}

namespace {

void* RunOwnerWaitProbeProducer(void* context) {
  std::unique_ptr<std::shared_ptr<OwnerWaitProbe>> start(
      static_cast<std::shared_ptr<OwnerWaitProbe>*>(context));
  const auto request = std::move(*start);
  start.reset();
  const double deadline = emscripten_get_now() + 2000.0;
  while (!request->sliceReturned.load(std::memory_order_acquire)) {
    const double remaining = deadline - emscripten_get_now();
    if (remaining <= 0.0) {
      donner::FatalAbort("owner-wait-probe.producer-deadline",
                         {{"sliceReturned", request->sliceReturned.load()}});
    }
    emscripten_futex_wait(&request->sliceReturned, 0, std::min(remaining, 1.0));
  }
  request->producerIsGpuOwner = donner::gpu::browser::IsBrowserGpuOwnerThread();
  if (request->producerIsGpuOwner) {
    donner::FatalAbort("owner-wait-probe.producer-is-owner");
  }
  // A real browser call, not the published serial, so this round trip has to run on the owner.
  request->serial = request->device->completedSerialFromBrowserForTesting();
  request->complete.store(1, std::memory_order_release);
  emscripten_futex_wake(&request->complete, 1);
  return nullptr;
}

double JoinOwnerWaitProbe(pthread_t producer, OwnerWaitProbe& request, double deadline) {
  const double startedMs = emscripten_get_now();
  const timespec expired{};
  while (true) {
    CheckOwnerProbeDeadline();
    const int joined = pthread_timedjoin_np(producer, nullptr, &expired);
    CheckOwnerProbeDeadline();
    if (joined == 0) {
      return emscripten_get_now() - startedMs;
    }
    const double remaining = deadline - emscripten_get_now();
    if (joined != ETIMEDOUT || remaining <= 0.0) {
      donner::FatalAbort("owner-wait-probe.join",
                         {{"joined", joined}, {"complete", request.complete.load()}});
    }
    emscripten_futex_wait(&request.complete, 1, std::min(remaining, 1.0));
  }
}

struct OwnerDispatchProbe {
  std::shared_ptr<donner::gpu::browser::BrowserDevice> device;
  uint32_t count = 0;
};

struct OwnerCompletionProgressProbe {
  std::shared_ptr<donner::gpu::browser::BrowserDevice> device;
  std::atomic<bool> running{true};
  std::atomic<bool> clientReturned{false};
  std::atomic<std::uint32_t> synchronousDispatches{0};
  std::atomic<std::uint32_t> progressRequests{0};
  std::uint64_t deviceId = 0;
  std::uint32_t logicalDevice = 0;
  std::uint64_t submitted = 0;
  std::atomic<std::uint64_t> completed{0};
  std::size_t pendingBefore = 0;
  std::atomic<std::size_t> pendingAfter{0};
  std::atomic<std::size_t> pendingForSubmission{0};
};

std::atomic<uint32_t> gDispatchProbeCompleted{0};
std::atomic<bool> gDispatchProbeRunning{false};
std::shared_ptr<OwnerCompletionProgressProbe> gCompletionProgressProbe;
donner::gpu::Texture gCompletionProgressProbeTexture;

bool HasControlledSubmissionPending(const OwnerCompletionProgressProbe& probe) {
  return probe.submitted > probe.completed.load(std::memory_order_acquire) &&
         probe.pendingAfter.load(std::memory_order_acquire) > probe.pendingBefore &&
         probe.pendingForSubmission.load(std::memory_order_acquire) > 0;
}

std::shared_ptr<donner::gpu::browser::BrowserDevice> CreateCompletionProgressProbeDevice(
    const donner::gpu::browser::BrowserDevice& ownerDevice, std::uint32_t& logicalDevice) {
  auto bridge = std::make_unique<donner::gpu::browser::EmscriptenBrowserBridge>();
  logicalDevice = bridge->logicalDeviceForTesting();
  auto request = donner::gpu::browser::BrowserDeviceRequest::Begin(std::move(bridge));
  if (request.state() != donner::gpu::browser::BrowserDeviceRequestState::Ready) {
    return nullptr;
  }
  auto taken = std::move(request).take();
  if (taken.hasError()) {
    return nullptr;
  }
  auto device = std::shared_ptr<donner::gpu::browser::BrowserDevice>(std::move(taken).result());
  if (!device->sharesBrowserDeviceForTesting(ownerDevice)) {
    return nullptr;
  }
  return device;
}

bool CanStartCompletionProgressProbe(
    const std::shared_ptr<donner::gpu::browser::BrowserDevice>& ownerDevice,
    bool requireRequestSlotIdle) {
  return ownerDevice != nullptr &&
         (gCompletionProgressProbe == nullptr ||
          !gCompletionProgressProbe->running.load(std::memory_order_acquire)) &&
         (!requireRequestSlotIdle ||
          !donner::gpu::browser::BrowserGpuOwnerCompletionProgressPendingForTesting());
}

bool SubmitCompletionProgressProbeWork(OwnerCompletionProgressProbe& probe) {
  auto texture = probe.device->createTexture(
      donner::gpu::TextureDescriptor{"completionProgressProbe",
                                     {1, 1},
                                     donner::gpu::TextureFormat::RGBA8Unorm,
                                     donner::gpu::TextureUsage::RenderAttachment});
  if (texture.hasError()) {
    return false;
  }
  donner::gpu::Texture textureHandle = std::move(texture).result();
  auto view = probe.device->createTextureView(
      textureHandle, donner::gpu::TextureViewDescriptor{"completionProgressProbe"});
  if (view.hasError()) {
    return false;
  }
  donner::gpu::TextureView viewHandle = std::move(view).result();
  auto encoder = probe.device->createCommandEncoder();
  if (encoder.hasError()) {
    return false;
  }
  donner::gpu::RenderPassDescriptor passDescriptor;
  passDescriptor.colorAttachments.push_back(
      donner::gpu::RenderPassColorAttachment{donner::gpu::TextureViewRef(viewHandle),
                                             donner::gpu::LoadOp::Clear,
                                             donner::gpu::StoreOp::Store,
                                             {0.0, 0.0, 0.0, 1.0}});
  auto pass = encoder.result()->beginRenderPass(passDescriptor);
  if (pass.hasError() || pass.result()->end().hasError()) {
    return false;
  }
  auto commands = encoder.result()->finish();
  if (commands.hasError()) {
    return false;
  }
  auto submitted = probe.device->submit(std::move(commands).result());
  if (submitted.hasError()) {
    return false;
  }
  probe.submitted = submitted.result();
  if (probe.device->destroyTextureView(std::move(viewHandle)).hasError()) {
    return false;
  }
  probe.pendingAfter.store(probe.device->pendingDestroyCountForTesting(),
                           std::memory_order_release);
  probe.pendingForSubmission.store(
      probe.device->pendingDestroyCountForSerialForTesting(probe.submitted),
      std::memory_order_release);
  const bool pending = HasControlledSubmissionPending(probe);
  if (pending) {
    gCompletionProgressProbeTexture = std::move(textureHandle);
  }
  return pending;
}

void* RunOwnerDispatchProbeProducer(void* context) {
  std::unique_ptr<OwnerDispatchProbe> run(static_cast<OwnerDispatchProbe*>(context));
  if (donner::gpu::browser::IsBrowserGpuOwnerThread()) {
    donner::FatalAbort("owner-dispatch-probe.producer-is-owner", {{"count", run->count}});
  }
  for (uint32_t i = 0; i < run->count; ++i) {
    // A real browser call, not the published serial: each one is a synchronous owner round trip.
    (void)run->device->completedSerialFromBrowserForTesting();
    gDispatchProbeCompleted.fetch_add(1, std::memory_order_release);
  }
  // Release the device before reporting the run finished.
  run.reset();
  gDispatchProbeRunning.store(false, std::memory_order_release);
  return nullptr;
}

/// Polls until one progress request is accepted or the probe's submission completes. Every device
/// shares one request slot, so a poll made while another device holds it is refused and has to be
/// repeated, as production callers do. The bound returns a client whose slot never frees, so the
/// test fails on its request count and not on a hang.
void PollUntilProgressAccepted(const OwnerCompletionProgressProbe& probe,
                               std::uint32_t acceptedBefore) {
  constexpr double kRefusedPollBudgetMs = 10000.0;
  constexpr double kRefusedPollIntervalMs = 1.0;
  const double deadline = emscripten_get_now() + kRefusedPollBudgetMs;
  while (true) {
    probe.device->pollCompletionOnce();
    const auto totals = donner::gpu::browser::ReadBrowserGpuOwnerDispatchTotals();
    if (totals.progressByCallingThread != acceptedBefore ||
        probe.device->completedSerial() >= probe.submitted || emscripten_get_now() >= deadline) {
      return;
    }
    emscripten_thread_sleep(kRefusedPollIntervalMs);
  }
}

void* RunOwnerCompletionProgressProbeProducer(void* context) {
  std::unique_ptr<std::shared_ptr<OwnerCompletionProgressProbe>> run(
      static_cast<std::shared_ptr<OwnerCompletionProgressProbe>*>(context));
  const std::shared_ptr<OwnerCompletionProgressProbe> probe = *run;
  if (donner::gpu::browser::IsBrowserGpuOwnerThread()) {
    donner::FatalAbort("owner-completion-progress-probe.producer-is-owner");
  }
  const auto before = donner::gpu::browser::ReadBrowserGpuOwnerDispatchTotals();
  PollUntilProgressAccepted(*probe, before.progressByCallingThread);
  const auto after = donner::gpu::browser::ReadBrowserGpuOwnerDispatchTotals();
  probe->synchronousDispatches.store(
      after.requestedByCallingThread - before.requestedByCallingThread, std::memory_order_release);
  probe->progressRequests.store(after.progressByCallingThread - before.progressByCallingThread,
                                std::memory_order_release);
  probe->clientReturned.store(true, std::memory_order_release);
  probe->running.store(false, std::memory_order_release);
  return nullptr;
}

}  // namespace

namespace donner::editor::wasm {

bool StartGpuOwnerDispatchProbeForTesting(
    const std::shared_ptr<gpu::browser::BrowserDevice>& device, uint32_t count) {
  if (!device || count == 0) {
    return false;
  }
  bool idle = false;
  if (!gDispatchProbeRunning.compare_exchange_strong(idle, true, std::memory_order_acq_rel)) {
    return false;
  }
  gDispatchProbeCompleted.store(0, std::memory_order_release);
  auto run = std::make_unique<OwnerDispatchProbe>(OwnerDispatchProbe{device, count});
  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
  pthread_t producer;
  const int created =
      pthread_create(&producer, &attributes, RunOwnerDispatchProbeProducer, run.get());
  pthread_attr_destroy(&attributes);
  if (created != 0) {
    gDispatchProbeRunning.store(false, std::memory_order_release);
    return false;
  }
  run.release();
  return true;
}

OwnerDispatchProbeProgress ReadGpuOwnerDispatchProbeForTesting() {
  const bool running = gDispatchProbeRunning.load(std::memory_order_acquire);
  return {gDispatchProbeCompleted.load(std::memory_order_acquire), running};
}

bool StartGpuOwnerCompletionProgressProbeForTesting(
    const std::shared_ptr<gpu::browser::BrowserDevice>& ownerDevice, bool submitPendingWork) {
  if (!CanStartCompletionProgressProbe(ownerDevice, submitPendingWork)) {
    return false;
  }
  gCompletionProgressProbeTexture = {};
  gCompletionProgressProbe.reset();
  std::uint32_t logicalDevice = 0;
  const auto device = CreateCompletionProgressProbeDevice(*ownerDevice, logicalDevice);
  if (!device) {
    return false;
  }
  auto probe = std::make_shared<OwnerCompletionProgressProbe>();
  probe->device = device;
  probe->deviceId = device->deviceId();
  probe->logicalDevice = logicalDevice;
  probe->completed.store(device->completedSerial(), std::memory_order_release);
  probe->submitted = device->lastSubmittedSerial();
  probe->pendingBefore = device->pendingDestroyCountForTesting();
  if (submitPendingWork && probe->pendingBefore != 0) {
    return false;
  }
  probe->pendingAfter.store(probe->pendingBefore, std::memory_order_release);
  if (submitPendingWork && !SubmitCompletionProgressProbeWork(*probe)) {
    return false;
  }
  if (!submitPendingWork && probe->completed.load(std::memory_order_acquire) < probe->submitted) {
    return false;
  }
  gCompletionProgressProbe = probe;
  auto run = std::make_unique<std::shared_ptr<OwnerCompletionProgressProbe>>(probe);
  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
  pthread_t producer;
  const int created =
      pthread_create(&producer, &attributes, RunOwnerCompletionProgressProbeProducer, run.get());
  pthread_attr_destroy(&attributes);
  if (created != 0) {
    gCompletionProgressProbeTexture = {};
    gCompletionProgressProbe.reset();
    return false;
  }
  run.release();
  return true;
}

OwnerCompletionProgressProbeResult ReadGpuOwnerCompletionProgressProbeForTesting() {
  if (gCompletionProgressProbe == nullptr) {
    return {};
  }
  return {
      .running = gCompletionProgressProbe->running.load(std::memory_order_acquire),
      .clientReturned = gCompletionProgressProbe->clientReturned.load(std::memory_order_acquire),
      .deviceId = gCompletionProgressProbe->deviceId,
      .logicalDevice = gCompletionProgressProbe->logicalDevice,
      .submitted = gCompletionProgressProbe->submitted,
      .completed = gCompletionProgressProbe->completed.load(std::memory_order_acquire),
      .pendingBefore = gCompletionProgressProbe->pendingBefore,
      .pendingAfter = gCompletionProgressProbe->pendingAfter.load(std::memory_order_acquire),
      .pendingForSubmission =
          gCompletionProgressProbe->pendingForSubmission.load(std::memory_order_acquire),
      .synchronousDispatches =
          gCompletionProgressProbe->synchronousDispatches.load(std::memory_order_acquire),
      .progressRequests =
          gCompletionProgressProbe->progressRequests.load(std::memory_order_acquire),
  };
}

bool PollGpuOwnerCompletionProgressProbeForTesting() {
  if (gCompletionProgressProbe == nullptr ||
      gCompletionProgressProbe->running.load(std::memory_order_acquire)) {
    return false;
  }
  gCompletionProgressProbe->device->poll();
  gCompletionProgressProbe->completed.store(gCompletionProgressProbe->device->completedSerial(),
                                            std::memory_order_release);
  gCompletionProgressProbe->pendingAfter.store(
      gCompletionProgressProbe->device->pendingDestroyCountForTesting(), std::memory_order_release);
  gCompletionProgressProbe->pendingForSubmission.store(
      gCompletionProgressProbe->device->pendingDestroyCountForSerialForTesting(
          gCompletionProgressProbe->submitted),
      std::memory_order_release);
  return true;
}

void ClearGpuOwnerCompletionProgressProbeForTesting() {
  if (gCompletionProgressProbe != nullptr &&
      gCompletionProgressProbe->running.load(std::memory_order_acquire)) {
    return;
  }
  gCompletionProgressProbeTexture = {};
  gCompletionProgressProbe.reset();
}

OwnerWaitProbeResult ExerciseGpuOwnerLibcWaitForTesting(
    const std::shared_ptr<gpu::browser::BrowserDevice>& device) {
  if (!gpu::browser::IsBrowserGpuOwnerThread()) {
    FatalAbort("owner-wait-probe.off-owner");
  }
  if (!device || gpu::browser::IsBrowserGpuOwnerDispatchActive() || gOwnerWaitProbe) {
    FatalAbort("owner-wait-probe.preconditions",
               {{"device", device != nullptr},
                {"dispatchActive", gpu::browser::IsBrowserGpuOwnerDispatchActive()},
                {"probeRunning", gOwnerWaitProbe != nullptr}});
  }
  static_assert(std::atomic<uint32_t>::is_always_lock_free);
  static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t));
  const auto request = std::make_shared<OwnerWaitProbe>();
  request->device = device;
  auto start = std::make_unique<std::shared_ptr<OwnerWaitProbe>>(request);
  const uint64_t initialSerial = device->completedSerial();
  const double deadline = emscripten_get_now() + 2000.0;
  request->ownerDeadline = deadline;
  gOwnerWaitProbe = request;
  pthread_t producer;
  if (const int created =
          pthread_create(&producer, nullptr, RunOwnerWaitProbeProducer, start.get());
      created != 0) {
    FatalAbort("owner-wait-probe.create-producer", {{"error", created}});
  }
  start.release();
  while (!request->complete.load(std::memory_order_acquire)) {
    const double remaining = deadline - emscripten_get_now();
    if (remaining <= 0.0) {
      FatalAbort("owner-wait-probe.complete-deadline",
                 {{"sliceReturned", request->sliceReturned.load()}});
    }
    emscripten_futex_wait(&request->complete, 0, remaining);
  }
  const double joinElapsedMs = JoinOwnerWaitProbe(producer, *request, deadline);
  if (request->serial < initialSerial || request->sliceMs <= 0.0) {
    FatalAbort("owner-wait-probe.result",
               {{"serial", static_cast<std::int64_t>(request->serial)},
                {"initialSerial", static_cast<std::int64_t>(initialSerial)},
                {"sliceUs", static_cast<std::int64_t>(request->sliceMs * 1000.0)}});
  }
  gOwnerWaitProbe.reset();
  return {request->serial, request->sliceMs, request->producerIsGpuOwner, joinElapsedMs};
}

}  // namespace donner::editor::wasm
