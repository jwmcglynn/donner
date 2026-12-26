/// @file
/// Metal backend implementation for \c donner::gpu::metal::MetalDevice, on Apple's metal-cpp.
///
/// metal-cpp has no automatic reference counting. Objects that outlive a call are owned by
/// `NS::SharedPtr`: `NS::TransferPtr` adopts the reference a `new` or `alloc` method returns, and
/// `NS::RetainPtr` adds one to an object something else owns. Raw pointers are borrowed. Copying an
/// empty `NS::SharedPtr` calls a member function on a null pointer, so slots are read as borrowed
/// pointers and owners are moved.
///
/// Every entry point that handles a Metal object holds a \ref ScopedAutoreleasePool, which drains
/// before it returns. Metal hands out command buffers, encoders and pass descriptors autoreleased,
/// and they reference every resource a submission uses; a thread that never drains a pool, such as
/// a renderer's worker, would otherwise keep each frame's resources resident until the thread
/// exits. Objects that outlive a call are owned, so a drain only drops the references
/// autoreleasing added.

#include "donner/gpu/metal/MetalDevice.h"

#include <TargetConditionals.h>
#include <objc/runtime.h>

#include <Foundation/Foundation.hpp>
#include <Metal/Metal.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "donner/base/Utils.h"
#include "donner/gpu/BufferMappingTable.h"
#include "donner/gpu/DeviceLost.h"
#include "donner/gpu/ExclusiveUseCheck.h"
#include "donner/gpu/GpuLimits.h"
#include "donner/gpu/metal/MetalSurface.h"
#include "donner/gpu/metal/ScopedAutoreleasePool.h"
#include "donner/gpu/shader/MslBindingMap.h"

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define DONNER_METAL_TSAN 1
#endif
#endif
#if defined(DONNER_METAL_TSAN)
#include <sanitizer/tsan_interface.h>
#endif

/// Error domain of a failed command buffer, which metal-cpp does not declare.
extern "C" NS::String* const MTLCommandBufferErrorDomain;

namespace donner::gpu::metal {

namespace {

/// Ensures \p table covers \p slotIndex and stores \p value there. Slots are value-initialized
/// (null for Metal objects, empty for optionals) until written.
template <typename T>
void SetSlot(std::vector<T>& table, uint32_t slotIndex, T value) {
  if (table.size() <= slotIndex) {
    table.resize(slotIndex + 1);
  }
  table[slotIndex] = std::move(value);
}

/// Returns the value at \p slotIndex, or a value-initialized T if out of range.
template <typename T>
T GetSlot(const std::vector<T>& table, uint32_t slotIndex) {
  return slotIndex < table.size() ? table[slotIndex] : T{};
}

/// Returns the Metal object at \p slotIndex, borrowed from the slot that owns it, or null if the
/// slot is empty or out of range.
template <typename T>
T* GetSlot(const std::vector<NS::SharedPtr<T>>& table, uint32_t slotIndex) {
  return slotIndex < table.size() ? table[slotIndex].get() : nullptr;
}

/// Returns a pointer to the record stored at \p slotIndex, or nullptr if the slot is empty.
template <typename Record>
const Record* FindRecord(const std::vector<std::optional<Record>>& table, uint32_t slotIndex) {
  if (slotIndex >= table.size() || !table[slotIndex].has_value()) {
    return nullptr;
  }
  return &table[slotIndex].value();
}

/// Sends the copying string initializer. metal-cpp wraps only the one that borrows its bytes, which
/// would leave an error holding a message that has been freed. Derives from `NS::Object` only to
/// reach its protected typed message send; it has no instances.
class StringFromBytes : public NS::Object {
public:
  /// Creates an owned string holding a copy of \p text, or null on invalid UTF-8.
  /// @param text UTF-8 text.
  static NS::String* Create(std::string_view text) {
    return sendMessage<NS::String*>(
        NS::String::alloc(), sel_registerName("initWithBytes:length:encoding:"),
        static_cast<const void*>(text.data()), static_cast<NS::UInteger>(text.size()),
        NS::StringEncoding{NS::UTF8StringEncoding});
  }
};

/// Converts UTF-8 text to an NS::String that owns its bytes; returns null on invalid UTF-8.
NS::SharedPtr<NS::String> ToNSString(std::string_view text) {
  return NS::TransferPtr(StringFromBytes::Create(text));
}

/// Extracts a readable message from an NS::Error, falling back to \p fallback when null.
std::string DescribeNSError(const NS::Error* error, std::string_view fallback) {
  if (error != nullptr) {
    if (const NS::String* description = error->localizedDescription()) {
      return std::string(description->utf8String());
    }
  }
  return std::string(fallback);
}

/// Creates an autoreleased error whose description is \p description.
/// @param domain Error domain. @param code Error code. @param description Readable message.
/// @param underlying Error this one wraps, or null.
NS::Error* MakeNSError(NS::String* domain, NS::Integer code, std::string_view description,
                       const NS::Error* underlying) {
  const NS::SharedPtr<NS::String> text = ToNSString(description);
  const NS::Object* const objects[] = {text.get(), underlying};
  const NS::Object* const keys[] = {NS::LocalizedDescriptionKey, NS::UnderlyingErrorKey};
  return NS::Error::error(domain, code,
                          NS::Dictionary::dictionary(objects, keys, underlying != nullptr ? 2 : 1));
}

MTL::PixelFormat ToMtlPixelFormat(TextureFormat format) {
  switch (format) {
    case TextureFormat::RGBA8Unorm: return MTL::PixelFormatRGBA8Unorm;
    case TextureFormat::BGRA8Unorm: return MTL::PixelFormatBGRA8Unorm;
    case TextureFormat::R8Unorm: return MTL::PixelFormatR8Unorm;
    case TextureFormat::RGBA32Float: return MTL::PixelFormatRGBA32Float;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated TextureFormat out of range");
  return MTL::PixelFormatRGBA8Unorm;
}

MTL::SamplerMinMagFilter ToMtlFilter(FilterMode mode) {
  switch (mode) {
    case FilterMode::Nearest: return MTL::SamplerMinMagFilterNearest;
    case FilterMode::Linear: return MTL::SamplerMinMagFilterLinear;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated FilterMode out of range");
  return MTL::SamplerMinMagFilterNearest;
}

MTL::SamplerAddressMode ToMtlAddressMode(AddressMode mode) {
  switch (mode) {
    case AddressMode::ClampToEdge: return MTL::SamplerAddressModeClampToEdge;
    case AddressMode::Repeat: return MTL::SamplerAddressModeRepeat;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated AddressMode out of range");
  return MTL::SamplerAddressModeClampToEdge;
}

MTL::VertexFormat ToMtlVertexFormat(VertexFormat format) {
  switch (format) {
    case VertexFormat::Float32x2: return MTL::VertexFormatFloat2;
    case VertexFormat::Float32x4: return MTL::VertexFormatFloat4;
    case VertexFormat::Uint32: return MTL::VertexFormatUInt;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated VertexFormat out of range");
  return MTL::VertexFormatFloat2;
}

MTL::VertexStepFunction ToMtlStepFunction(VertexStepMode mode) {
  switch (mode) {
    case VertexStepMode::Vertex: return MTL::VertexStepFunctionPerVertex;
    case VertexStepMode::Instance: return MTL::VertexStepFunctionPerInstance;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated VertexStepMode out of range");
  return MTL::VertexStepFunctionPerVertex;
}

MTL::BlendFactor ToMtlBlendFactor(BlendFactor factor) {
  switch (factor) {
    case BlendFactor::Zero: return MTL::BlendFactorZero;
    case BlendFactor::One: return MTL::BlendFactorOne;
    case BlendFactor::SrcAlpha: return MTL::BlendFactorSourceAlpha;
    case BlendFactor::OneMinusSrcAlpha: return MTL::BlendFactorOneMinusSourceAlpha;
    case BlendFactor::OneMinusDstAlpha: return MTL::BlendFactorOneMinusDestinationAlpha;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated BlendFactor out of range");
  return MTL::BlendFactorZero;
}

MTL::BlendOperation ToMtlBlendOperation(BlendOperation operation) {
  switch (operation) {
    case BlendOperation::Add: return MTL::BlendOperationAdd;
    case BlendOperation::Max: return MTL::BlendOperationMax;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated BlendOperation out of range");
  return MTL::BlendOperationAdd;
}

MTL::ColorWriteMask ToMtlColorWriteMask(ColorWriteMask mask) {
  MTL::ColorWriteMask result = MTL::ColorWriteMaskNone;
  if (HasAllFlags(mask, ColorWriteMask::Red)) {
    result |= MTL::ColorWriteMaskRed;
  }
  if (HasAllFlags(mask, ColorWriteMask::Green)) {
    result |= MTL::ColorWriteMaskGreen;
  }
  if (HasAllFlags(mask, ColorWriteMask::Blue)) {
    result |= MTL::ColorWriteMaskBlue;
  }
  if (HasAllFlags(mask, ColorWriteMask::Alpha)) {
    result |= MTL::ColorWriteMaskAlpha;
  }
  return result;
}

MTL::LoadAction ToMtlLoadAction(LoadOp op) {
  switch (op) {
    case LoadOp::Clear: return MTL::LoadActionClear;
    case LoadOp::Load: return MTL::LoadActionLoad;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated LoadOp out of range");
  return MTL::LoadActionClear;
}

MTL::StoreAction ToMtlStoreAction(StoreOp op) {
  switch (op) {
    case StoreOp::Store: return MTL::StoreActionStore;
    case StoreOp::Discard: return MTL::StoreActionDontCare;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated StoreOp out of range");
  return MTL::StoreActionStore;
}

MTL::PrimitiveType ToMtlPrimitiveType(PrimitiveTopology topology) {
  switch (topology) {
    case PrimitiveTopology::TriangleList: return MTL::PrimitiveTypeTriangle;
    case PrimitiveTopology::TriangleStrip: return MTL::PrimitiveTypeTriangleStrip;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated PrimitiveTopology out of range");
  return MTL::PrimitiveTypeTriangle;
}

/// How long presenting waits for the frame's own work while neither that work nor the work it
/// waits behind makes progress, before reporting that the frame is not showing. Measured from the
/// last progress, so a heavy frame or a long backlog is never cut off, while a wedged GPU does not
/// stall the caller indefinitely.
constexpr double kPresentCompletionTimeoutSeconds = 5.0;

/// How long a submission waits for room among the command buffers in flight while neither this
/// device nor a device its waiting work depends on completes any. A device that stops completing
/// work for this long is treated as hung. The bound runs from the last progress, not from the
/// start of the wait, so it does not restart for each new wait on the same stalled work.
constexpr double kSubmissionStallTimeoutSeconds = 5.0;

/// Longest one submission waits for room in all, however much progress it sees meanwhile.
constexpr double kSubmissionWaitCapSeconds = 60.0;

/// How long the drain at teardown waits while none of the work it waits for makes progress.
constexpr std::chrono::milliseconds kTeardownStallTimeout{5000};

/// A completion whose publication \ref MetalDevice::holdNextCompletionForTest parked.
struct ParkedCompletion {
  uint64_t serial = 0;             //!< Serial of the parked submission.
  NS::SharedPtr<NS::Error> error;  //!< Execution error the handler observed, or null.
  uint64_t uploadBytes = 0;        //!< Staging bytes the submission reserved.
  uint64_t payloadBytes = 0;       //!< Payload bytes the submission reserved.
};

/**
 * One device's completion record: the serials it has committed and completed, the upload bytes
 * still in flight, the first execution error, its progress clock, and the shared event that orders
 * another queue's work after this device's.
 *
 * Held by shared_ptr because holders beyond the device may outlive it:
 * - Metal runs the command-buffer completion handlers that publish into it on a Metal-internal
 *   thread.
 * - Consumers on other devices read its serials, error flag and progress through
 *   \ref MetalSubmissionCompletion.
 * - Each \ref MetalExportedTexture keeps it for the consumers of that texture. A consumer that
 *   shares this device's root loss condition has its command buffers wait on
 *   \ref completionEvent for the serial it reads after; any other consumer waits on the host.
 * - Such a consumer device holds it while it encodes that wait, and weakly while the waiting
 *   submission is outstanding.
 * - The root's loss condition holds it weakly as a \ref DeviceLossRelease, so \ref releaseOnLoss
 *   runs once the loss is declared, by whoever declares it, or at once if it already had been
 *   when this device registered.
 *
 * The device's own buffer mapping host also keeps a reference, to read its error flag.
 */
struct CompletionState final : DeviceLossRelease {
  /// Highest serial through which every submission's completion has been published. Advanced
  /// only in serial order, under \ref watermarkMutex.
  std::atomic<uint64_t> completedSerial{0};
  /// Highest serial whose command buffers have been committed to the queue.
  std::atomic<uint64_t> committedSerial{0};
  /// Signalled with the completed serial as it advances, so another device's queue can wait on
  /// the GPU for this device's work: a consumer's command buffer waits for the serial it reads
  /// after. Signalled from the completion path rather than encoded on the GPU, so work that failed
  /// still releases whatever waits for it.
  NS::SharedPtr<MTL::SharedEvent> completionEvent;
  /// Value \ref completionEvent was last signalled with; guarded by \ref watermarkMutex, which
  /// is what keeps the event's value from ever going down.
  uint64_t signaledSerial = 0;
  std::atomic<uint64_t> inFlightStagingBytes{0};  //!< Accepted uploads awaiting completion.
  std::atomic<uint64_t> inFlightPayloadBytes{0};  //!< Logical bytes charged to the upload budget.
  std::atomic<bool> hadError{false};  //!< True once any command buffer reported an error.
  /// Submissions whose completion handlers have all run, parked ones included. Test observable.
  std::atomic<uint64_t> handlersRun{0};
  /// Command buffers whose completion handlers have run, which only ever grows. Test observable;
  /// see \ref MetalDevice::commandBuffersCompletedForTest.
  std::atomic<uint64_t> commandBuffersCompleted{0};
  /// Loss condition of the backend root, shared with every device over it. A failed command
  /// buffer declares it, so the handler holds it rather than reaching through the device.
  std::shared_ptr<DeviceLostState> rootLoss;
  std::mutex mutex;                        //!< Guards errorMessage, heldSerial and parked.
  std::string errorMessage;                //!< Message of the first captured execution error.
  std::optional<uint64_t> heldSerial;      //!< Serial whose completion a test holds.
  std::optional<ParkedCompletion> parked;  //!< That completion, once its handler ran.
  /// Serializes advances of \ref completedSerial and guards \ref finishedAhead.
  std::mutex watermarkMutex;
  /// Serials published while an earlier serial's completion was still outstanding.
  std::set<uint64_t> finishedAhead;
  /// Command buffers committed whose completion handlers have not run yet, which is what the
  /// backstop on work in flight counts; guarded by \ref watermarkMutex.
  uint64_t buffersOutstanding = 0;
  /// When this device last made progress, as steady-clock ticks: when one of its command buffers
  /// last completed, or when work was committed to an idle device. Written under
  /// \ref watermarkMutex; atomic so that a device whose work waits on this one can read it.
  std::atomic<std::chrono::steady_clock::rep> lastProgressTicks{0};
  /// Notified under \ref watermarkMutex whenever a command buffer completes, the completed serial
  /// advances or the root is declared lost, which is what a submission waiting for room and a
  /// wait for a serial sleep on.
  std::condition_variable completionAdvanced;
  /// Clock a test installed in place of the steady clock; see
  /// \ref MetalDevice::setProgressClockForTest. Set once, under \ref watermarkMutex, before the
  /// device's first submission, and never changed afterwards. Completion handlers read it under
  /// that lock. Threads that submit or wait read it without the lock; the install happens before
  /// any of them, since it must precede the first submission.
  std::shared_ptr<TestProgressClock> testClock;
  /// When a wait last found its work pending, as ticks of \ref now, or the lowest value when none
  /// has; see \ref MetalDevice::lastPendingWaitLookForTest.
  std::atomic<std::chrono::steady_clock::rep> pendingWaitLookTicks{
      std::numeric_limits<std::chrono::steady_clock::rep>::min()};

  /// The time every bounded wait of this device judges by: the steady clock, or \ref testClock.
  std::chrono::steady_clock::time_point now() const {
    return testClock ? testClock->now() : std::chrono::steady_clock::now();
  }

  /// Records that a wait looked at \p at and found its work pending, then sleeps until
  /// \ref completionAdvanced is notified or, without a \ref testClock, until \p deadline. Under a
  /// test clock no real deadline applies: the wait sleeps until a completion or a clock advance
  /// notifies it. Requires \p lock on \ref watermarkMutex.
  /// @param lock Lock held on \ref watermarkMutex. @param at When the wait looked, on \ref now.
  /// @param deadline When the wait next has to judge its bounds, on \ref now.
  void sleepUntilLocked(std::unique_lock<std::mutex>& lock,
                        std::chrono::steady_clock::time_point at,
                        std::chrono::steady_clock::time_point deadline) {
    pendingWaitLookTicks.store(at.time_since_epoch().count(), std::memory_order_release);
    if (testClock) {
      completionAdvanced.wait(lock);
    } else {
      completionAdvanced.wait_until(lock, deadline);
    }
  }

  /// Records the current time as this device's last progress. Requires \ref watermarkMutex.
  void noteProgressLocked() {
    lastProgressTicks.store(now().time_since_epoch().count(), std::memory_order_release);
  }

  /// When this device last made progress; see \ref lastProgressTicks.
  std::chrono::steady_clock::time_point lastProgress() const {
    return std::chrono::steady_clock::time_point(
        std::chrono::steady_clock::duration(lastProgressTicks.load(std::memory_order_acquire)));
  }

  /// Counts \p buffers command buffers about to be committed as outstanding. Work committed to an
  /// idle device starts its progress clock, so a stall is measured from when work was first
  /// outstanding rather than from a completion long before it.
  /// @param buffers Command buffers about to be committed.
  void noteCommitted(uint64_t buffers) {
    std::lock_guard<std::mutex> lock(watermarkMutex);
    if (buffersOutstanding == 0) {
      noteProgressLocked();
    }
    buffersOutstanding += buffers;
  }

  /// Signals \ref completionEvent with \p serial if that raises it. Requires \ref watermarkMutex.
  /// @param serial Value to signal.
  void signalCompletionLocked(uint64_t serial) {
    if (completionEvent && serial > signaledSerial) {
      signaledSerial = serial;
      completionEvent->setSignaledValue(serial);
    }
  }

  /// A declared loss releases every command buffer of another device waiting on this device's
  /// work: this device's queue may never complete it, and the waiter's teardown and bounded waits
  /// would otherwise sit behind that wait. No value a waiter can ask for is above the one
  /// signalled, so no later completion lowers it.
  ///
  /// It also wakes a submission of this device waiting for room in flight, which then sees the
  /// loss. Runs on whichever thread declares the loss, so it drains its own autorelease pool.
  void releaseOnLoss() override {
    const ScopedAutoreleasePool autoreleasePool;
    std::lock_guard<std::mutex> lock(watermarkMutex);
    signalCompletionLocked(std::numeric_limits<uint64_t>::max());
    completionAdvanced.notify_all();
  }
};

/// What one submission's command buffers reported, gathered until the last of them finishes.
struct SubmissionOutcome {
  explicit SubmissionOutcome(size_t buffers) : buffersRemaining(buffers) {}

  std::atomic<size_t> buffersRemaining;  //!< Buffers whose handlers have not run yet.
  std::mutex mutex;                      //!< Guards firstError.
  NS::SharedPtr<NS::Error> firstError;   //!< First execution error any buffer reported.
};

/**
 * Tells ThreadSanitizer that attaching a submission's completion handlers happens before Metal runs
 * them.
 *
 * `addCompletedHandler` copies the handler block, and the block's copy of the state it captured is
 * written on the submitting thread. Metal runs the handler on its own completion thread, once the
 * command buffer has completed. Metal orders the two: a handler has to be added before `commit`,
 * and the completion thread only runs the handlers a committed buffer was given. Metal is not
 * instrumented, so ThreadSanitizer cannot see that order, and it reported the handler's first read
 * of the captured state as a race. The submitting thread releases a token for the submission once
 * every handler is attached, and each handler acquires it before reading anything else. Outside
 * ThreadSanitizer builds both compile to nothing.
 *
 * @param token Address identifying the submission; the same on both sides.
 */
void PublishCompletionHandoff([[maybe_unused]] const void* token) {
#if defined(DONNER_METAL_TSAN)
  __tsan_release(const_cast<void*>(token));
#endif
}

/// Counterpart of \ref PublishCompletionHandoff, called first in a completion handler.
/// @param token The submission's token.
void ReceiveCompletionHandoff([[maybe_unused]] const void* token) {
#if defined(DONNER_METAL_TSAN)
  __tsan_acquire(const_cast<void*>(token));
#endif
}

/// The execution error an injected command-buffer failure reports.
NS::Error* InjectedCommandBufferFailure() {
  return MakeNSError(MTLCommandBufferErrorDomain, MTL::CommandBufferErrorInternal,
                     "injected command buffer failure", nullptr);
}

/// Publishes one submission's completion: its execution error, if any, then its returned upload
/// reservation, then its serial, then a diagnostic line for a failure.
///
/// The serial advances only in order: a submission published while an earlier one is still
/// outstanding waits in \ref CompletionState::finishedAhead until that one is published, so a
/// serial a waiter sees complete always carries the outcome of every submission through it.
/// @param state Completion state of the device. @param serial Serial of the submission.
/// @param executionError Error the submission's work reported, or null.
/// @param uploadBytes Staging bytes to return. @param payloadBytes Payload bytes to return.
void PublishCompletion(CompletionState& state, uint64_t serial, const NS::Error* executionError,
                       uint64_t uploadBytes, uint64_t payloadBytes) {
  std::string message;
  bool declaredLoss = false;
  if (executionError != nullptr) {
    message = DescribeNSError(executionError, "Metal command buffer execution failed");
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      if (state.errorMessage.empty()) {
        state.errorMessage = message;
      }
    }
    // Work that failed on the GPU leaves the root in an unknown state for every device over
    // it. The backend reported this loss, so it carries no wait site, and it is declared before
    // the error flag and the serial below so that no waiter that sees either one can give up
    // first and claim the loss as its own timeout.
    declaredLoss = DeclareDeviceLost(*state.rootLoss);
    state.hadError.store(true, std::memory_order_release);
  }

  // Make the reservation available before a completion waiter observes this serial.
  state.inFlightStagingBytes.fetch_sub(uploadBytes, std::memory_order_release);
  state.inFlightPayloadBytes.fetch_sub(payloadBytes, std::memory_order_release);

  {
    // Taking this lock after the stores above orders them before whichever publication later
    // advances the serial past this one, so its release store carries them to the waiter.
    std::lock_guard<std::mutex> lock(state.watermarkMutex);
    uint64_t completed = state.completedSerial.load(std::memory_order_relaxed);
    if (serial != completed + 1) {
      state.finishedAhead.insert(serial);
    } else {
      completed = serial;
      while (!state.finishedAhead.empty() && *state.finishedAhead.begin() == completed + 1) {
        completed = *state.finishedAhead.begin();
        state.finishedAhead.erase(state.finishedAhead.begin());
      }
      state.completedSerial.store(completed, std::memory_order_release);
      state.signalCompletionLocked(completed);
      // Wakes a serial wait, which ends once the completed serial reaches its own.
      state.completionAdvanced.notify_all();
    }
  }

  // Logged last, so a slow stream never delays a waiter. A failure that arrives after another
  // wait already declared the loss is still reported, as the actual cause behind it.
  if (declaredLoss) {
    LogDeclaredDeviceLoss(("a Metal command buffer failed: " + message).c_str());
  } else if (executionError != nullptr) {
    std::fprintf(stderr,
                 "[gpu] A Metal command buffer failed on a device already declared lost: %s\n",
                 message.c_str());
  }
}

/// Records one command buffer's outcome. The buffer leaves the count in flight at once, as this
/// device's progress, whatever becomes of its submission's completion. The last buffer of its
/// submission to finish then publishes the submission's completion, failed when any buffer reported
/// an error, or parks it when a test holds it.
/// @param state Completion state of the device. @param outcome Outcome of the buffer's submission.
/// @param bufferError Error this buffer reported, or null. @param serial Serial of the submission.
/// @param bufferIndex Zero-based position in the submission.
/// @param held Whether a test holds this submission's completion.
/// @param uploadBytes Staging bytes to return. @param payloadBytes Payload bytes to return.
void FinishCommandBuffer(CompletionState& state, SubmissionOutcome& outcome,
                         const NS::Error* bufferError, uint64_t serial, size_t bufferIndex,
                         bool held, uint64_t uploadBytes, uint64_t payloadBytes) {
  {
    std::lock_guard<std::mutex> lock(state.watermarkMutex);
    // Every buffer is counted in before it is committed, so none can finish uncounted. A debug
    // build stops on an accounting bug here; a release build keeps the count from wrapping.
    assert(state.buffersOutstanding > 0 && "a Metal command buffer finished without being counted");
    if (state.buffersOutstanding > 0) {
      --state.buffersOutstanding;
    }
    state.noteProgressLocked();
    // After the progress stamp, so a case that sees the count also sees the progress it made.
    state.commandBuffersCompleted.fetch_add(1, std::memory_order_release);
    state.completionAdvanced.notify_all();
  }
  if (bufferError != nullptr) {
    std::lock_guard<std::mutex> lock(outcome.mutex);
    if (!outcome.firstError) {
      outcome.firstError = NS::RetainPtr(
          MakeNSError(bufferError->domain(), bufferError->code(),
                      std::format("submission {}, command buffer {}: {}", serial, bufferIndex,
                                  DescribeNSError(bufferError, "no error description")),
                      bufferError));
    }
  }
  if (outcome.buffersRemaining.fetch_sub(1, std::memory_order_acq_rel) != 1) {
    return;
  }
  NS::SharedPtr<NS::Error> executionError;
  {
    std::lock_guard<std::mutex> lock(outcome.mutex);
    executionError = std::move(outcome.firstError);
  }
  bool parked = false;
  if (held) {
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.heldSerial == serial) {
      state.parked = ParkedCompletion{serial, std::move(executionError), uploadBytes, payloadBytes};
      parked = true;
    }
  }
  if (!parked) {
    PublishCompletion(state, serial, executionError.get(), uploadBytes, payloadBytes);
  }
  state.handlersRun.fetch_add(1, std::memory_order_release);
}

/// Address that identifies the Metal backend in a \ref BackendDeviceIdentity. Its value differs
/// from every other backend's tag so no constant merging can give two backends one address.
constexpr char kMetalTextureShareFamily = 'M';

/// A Metal texture exported to another runtime device over the same `MTLDevice`. Holding the
/// texture strongly is what keeps the allocation alive for as long as any export token or
/// registration names it; whichever thread drops the last reference releases it.
class MetalExportedTexture final : public ExportedTextureBacking {
public:
  /// @param texture The exported texture. @param producer Completion of the device exporting it.
  MetalExportedTexture(NS::SharedPtr<MTL::Texture> texture,
                       std::shared_ptr<CompletionState> producer)
      : texture_(std::move(texture)), producer_(std::move(producer)) {}

  /// The exported texture.
  MTL::Texture* texture() const { return texture_.get(); }
  /// Completion of the device that exported the texture, whose event a consumer waits on.
  const std::shared_ptr<CompletionState>& producer() const { return producer_; }

private:
  NS::SharedPtr<MTL::Texture> texture_;
  std::shared_ptr<CompletionState> producer_;
};

/// A device's completion as consumers on other threads read it: the counter the command-buffer
/// handlers advance, the error flag they set, and the device's own progress clock.
class MetalSubmissionCompletion final : public SubmissionCompletion {
public:
  explicit MetalSubmissionCompletion(std::shared_ptr<CompletionState> state)
      : state_(std::move(state)) {}

  uint64_t completedSerial() const override {
    return state_->completedSerial.load(std::memory_order_acquire);
  }
  uint64_t committedSerial() const override {
    return state_->committedSerial.load(std::memory_order_acquire);
  }
  bool failed() const override { return state_->hadError.load(std::memory_order_acquire); }
  std::optional<std::chrono::steady_clock::time_point> lastProgress() const override {
    return state_->lastProgress();
  }

private:
  std::shared_ptr<CompletionState> state_;
};

}  // namespace

/// Metal state of a MetalDevice: the Metal device and queue plus per-resource slot
/// tables mirroring the validated slot indices handed to the `on*` hooks.
struct MetalDevice::Impl {
  NS::SharedPtr<MTL::Device> device;               //!< The Metal device; set by Create.
  NS::SharedPtr<MTL::CommandQueue> commandQueue;   //!< Lazily created on first submit.
  NS::SharedPtr<MTL::SharedEvent> submissionGate;  //!< Optional test-controlled execution pause.
  /// Turns handed to command buffers encoded while \ref submissionGate is installed.
  uint64_t submissionGateTickets = 0;

  /// A bind group plus the layout slot it was created against (for per-binding visibility).
  struct BindGroupRecord {
    BindGroupDescriptor descriptor;  //!< Validated creation descriptor (entries).
    /// Snapshot of the layout the group was created against, taken at creation time. Layouts
    /// are immutable value descriptors, so the copy stays correct even if the layout object is
    /// destroyed and its slot recycled; encode never looks the layout up by slot.
    BindGroupLayoutDescriptor layout;
    std::array<uint32_t, shader::kMslBufferBindingCount> bufferLengths{};
  };

  /// A compiled render pipeline plus the encoder state every draw through it uses (cull mode
  /// is encoder state in Metal, so it is applied when the pipeline binds).
  struct RenderPipelineRecord {
    NS::SharedPtr<MTL::RenderPipelineState> state;                 //!< Compiled pipeline state.
    PrimitiveTopology topology = PrimitiveTopology::TriangleList;  //!< Pipeline topology.
    CullMode cullMode = CullMode::None;                            //!< Pipeline cull mode.
    std::vector<uint32_t>
        vertexBufferIndices;     //!< Metal argument index for each active vertex slot.
    bool usesBindGroup = false;  //!< The pipeline declares resource group zero.
  };

  std::vector<NS::SharedPtr<MTL::Buffer>> buffers;            //!< Buffer slots.
  std::vector<NS::SharedPtr<MTL::Texture>> textures;          //!< Texture slots.
  std::vector<std::optional<uint32_t>> textureViewToTexture;  //!< View slot -> texture slot.
  std::vector<NS::SharedPtr<MTL::SamplerState>> samplers;     //!< Sampler slots.
  std::vector<std::optional<BindGroupLayoutDescriptor>> bindGroupLayouts;  //!< Layout slots.
  std::vector<std::optional<BindGroupRecord>> bindGroups;                  //!< Bind group slots.
  std::vector<std::optional<PipelineLayoutDescriptor>> pipelineLayouts;    //!< Pipeline layouts.
  std::vector<NS::SharedPtr<MTL::Library>> shaderLibraries;                //!< Shader module slots.
  /// A compiled compute pipeline plus the threadgroup shape every dispatch through it uses;
  /// Metal takes that shape at dispatch time rather than from the pipeline state object.
  struct ComputePipelineRecord {
    NS::SharedPtr<MTL::ComputePipelineState> state;  //!< Compiled pipeline state.
    WorkgroupSize workgroupSize;                     //!< Declared threads per threadgroup.
  };

  std::vector<std::optional<RenderPipelineRecord>> renderPipelines;    //!< Render pipeline slots.
  std::vector<std::optional<ComputePipelineRecord>> computePipelines;  //!< Compute pipeline slots.

  std::shared_ptr<CompletionState> completionState =
      std::make_shared<CompletionState>();  //!< Shared beyond the device; see CompletionState.

  /// One-shot test hook invoked after encoding and before committing a submission.
  std::function<void()> beforeQueueSubmitHookForTest;

  /// One producer's work the submission being encoded waits for on the GPU.
  struct PendingSourceWait {
    std::shared_ptr<CompletionState> producer;  //!< Producer whose event is waited on.
    uint64_t serial = 0;                        //!< Value the event has to reach.
  };
  /// Waits the submission being encoded places at the start of its first command buffer, one per
  /// producer with the latest serial it needs. Set and cleared around one \ref onSubmit.
  std::vector<PendingSourceWait> pendingSourceWaits;
  /// One producer a committed submission waits on, and the serial it waits for.
  struct AwaitedProducer {
    /// Completion of the producer. Weak, so a producer's teardown is not delayed by a consumer's
    /// record of it.
    std::weak_ptr<CompletionState> producer;
    uint64_t serial = 0;  //!< Producer serial the submission's GPU wait is for.
    /// The producer's last progress when this device first saw \ref serial complete. Meeting the
    /// wait is progress for this device; the producer's later work is not.
    std::optional<std::chrono::steady_clock::time_point> metAt;
  };
  /// The producers a committed submission waits on, kept while it is outstanding so a wait for
  /// room can tell work held behind a progressing producer from work that is stuck.
  struct OutstandingSources {
    uint64_t serial = 0;                     //!< Serial of the submission.
    std::vector<AwaitedProducer> producers;  //!< Each producer it waits on.
  };
  /// Uncompleted submissions that wait on another device, in serial order. Touched only by the
  /// submitting thread.
  std::deque<OutstandingSources> outstandingSources;
  /// \ref completionState as exports of this device's textures report it; created on the first
  /// export.
  std::shared_ptr<const SubmissionCompletion> exportCompletion;

  /// Open host mappings and the Metal facts they are judged against. Created on the first
  /// mapping; the concrete host is defined with the mapping hooks at the end of this file.
  std::unique_ptr<BufferMappingHost> mappingHost;
  std::unique_ptr<BufferMappingTable> mappingTable;

  /// A host write waiting for the queue, retaining its exact native destination.
  struct PendingWrite {
    uint32_t slotIndex = 0;
    NS::SharedPtr<MTL::Buffer> buffer;
    NS::SharedPtr<MTL::Texture> texture;
    uint64_t offsetBytes = 0;
    Extent2d size;
    Origin2d origin;
    uint32_t bytesPerRow = 0;
    uint64_t payloadBytes = 0;
    std::vector<uint8_t> bytes;
  };

  std::vector<PendingWrite> pendingWrites;
  std::vector<uint64_t> bufferUploadSerials;
  std::vector<uint64_t> textureUploadSerials;
  uint64_t uploadStagingByteBudget = kMaxBufferByteSize;
  std::chrono::milliseconds unalignedWriteTimeout = std::chrono::seconds(5);
  uint64_t pendingStagingBytes = 0;
  uint64_t pendingPayloadBytes = 0;
  uint64_t stagingAllocations = 0;
  uint64_t submittedUploadBatches = 0;
  uint64_t unalignedWriteWaits = 0;

  static constexpr uint64_t StagingSize(uint64_t byteCount) {
    return (byteCount + 255u) & ~uint64_t{255};
  }

  bool hasPendingWrite(const MTL::Buffer* buffer, const MTL::Texture* texture) const {
    return std::ranges::any_of(pendingWrites, [&](const PendingWrite& write) {
      return write.buffer.get() == buffer && write.texture.get() == texture;
    });
  }

  /// Reuses an identical destination range while keeping the newest write last in queue order.
  Result<PendingWrite*> queueWrite(PendingWrite write, size_t byteCount) {
    const auto previous = std::ranges::find_if(pendingWrites, [&](const PendingWrite& pending) {
      return pending.buffer == write.buffer && pending.texture == write.texture &&
             pending.offsetBytes == write.offsetBytes && pending.size == write.size &&
             pending.origin == write.origin && pending.bytes.size() == byteCount;
    });
    const uint64_t replacedStagingBytes =
        previous == pendingWrites.end() ? 0 : StagingSize(previous->bytes.size());
    const uint64_t replacedPayloadBytes =
        previous == pendingWrites.end() ? 0 : previous->payloadBytes;
    const uint64_t queuedStagingBytes =
        pendingStagingBytes - replacedStagingBytes + StagingSize(byteCount);
    const uint64_t queuedPayloadBytes =
        pendingPayloadBytes - replacedPayloadBytes + write.payloadBytes;
    const uint64_t inFlightPayloadBytes =
        completionState->inFlightPayloadBytes.load(std::memory_order_acquire);
    const uint64_t inFlightStagingBytes =
        completionState->inFlightStagingBytes.load(std::memory_order_acquire);
    const uint64_t packedBudget = std::max(kMaxBufferByteSize, uploadStagingByteBudget);
    if (queuedStagingBytes > kMaxBufferByteSize || queuedPayloadBytes > uploadStagingByteBudget ||
        inFlightPayloadBytes > uploadStagingByteBudget - queuedPayloadBytes ||
        inFlightStagingBytes > packedBudget - queuedStagingBytes ||
        (previous == pendingWrites.end() && pendingWrites.size() >= 16'384)) {
      return GpuError{
          GpuErrorType::LimitExceeded,
          std::format(
              "Metal upload budget exceeded: {} queued / {} in-flight payload bytes "
              "(limit {}), {} queued / {} in-flight packed bytes (limit {}), {} pending writes",
              queuedPayloadBytes, inFlightPayloadBytes, uploadStagingByteBudget, queuedStagingBytes,
              inFlightStagingBytes, packedBudget, pendingWrites.size())};
    }
    if (previous != pendingWrites.end()) {
      write.bytes = std::move(previous->bytes);
      pendingWrites.erase(previous);
    }
    write.bytes.resize(byteCount);
    pendingStagingBytes = queuedStagingBytes;
    pendingPayloadBytes = queuedPayloadBytes;
    pendingWrites.push_back(std::move(write));
    return &pendingWrites.back();
  }

  void discardPendingWrites(const MTL::Buffer* buffer, const MTL::Texture* texture) {
    std::erase_if(pendingWrites, [&](const PendingWrite& write) {
      if (write.buffer.get() != buffer || write.texture.get() != texture) {
        return false;
      }
      pendingStagingBytes -= StagingSize(write.bytes.size());
      pendingPayloadBytes -= write.payloadBytes;
      return true;
    });
  }

  /// Mutable state threaded through the encoding of one command stream. Its Metal objects are
  /// borrowed: the submission's autorelease pool owns the command buffer and encoders, and the
  /// slots and pending writes own the buffers.
  struct EncodingState {
    MTL::CommandBuffer* commandBuffer = nullptr;           //!< Command buffer being encoded.
    MTL::RenderCommandEncoder* renderEncoder = nullptr;    //!< Active render encoder, or null.
    MTL::ComputeCommandEncoder* computeEncoder = nullptr;  //!< Active compute encoder, or null.
    /// Topology of the bound pipeline; Metal takes it per draw call rather than from the
    /// pipeline state object.
    PrimitiveTopology currentTopology = PrimitiveTopology::TriangleList;
    const RenderPipelineRecord* currentRenderPipeline = nullptr;
    std::optional<ResourceIdentity> renderBindGroup;
    bool renderInputsDirty =
        true;  //!< Rebind after active layout or resource changes, not each draw.
    std::array<std::optional<SetVertexBufferCommand>, kMaxVertexBuffers> vertexBindings;
    /// Index buffer bound in the active render encoder. Metal takes the index buffer per draw
    /// call, so the binding is only applied when an indexed draw is encoded.
    std::optional<SetIndexBufferCommand> indexBinding;
    /// Threadgroup shape of the bound compute pipeline, applied at dispatch.
    WorkgroupSize currentWorkgroupSize;
    // Bind-group records stay stable throughout synchronous submission encoding.
    /// Identity of the bind group whose length table is already bound on this encoder, keyed
    /// by (slot, generation) rather than by record address so a recycled slot cannot read as a
    /// hit. Reset whenever an encoder begins.
    std::optional<ResourceIdentity> lengthTableGroup;
    std::vector<MTL::Buffer*> hostReadBuffers;  //!< GPU-written buffers needing CPU visibility.
  };

  /// Marks the fixed length table and vertex-visible resource arguments occupied by the layout.
  /// @param descriptor Pipeline declaring the resource layout.
  Result<std::array<bool, shader::kMslVertexBufferIndex + 1>> vertexArgumentOccupancy(
      const RenderPipelineDescriptor& descriptor) const;

  /// Finds free vertex-stage argument indices without reducing resource-binding capacity.
  /// @param descriptor Pipeline whose active vertex buffers and resource layout are reserved.
  Result<std::vector<uint32_t>> vertexBufferIndices(
      const RenderPipelineDescriptor& descriptor) const;

  /// Applies only resources read by the active pipeline, then its logical vertex bindings.
  /// @param state Current render encoder and recorded bindings.
  Status bindRenderInputs(EncodingState& state);

  /// Opens a render encoder for a recorded pass and configures its color attachments.
  /// @param state Encoding state.
  /// @param beginPass Recorded command.
  Status beginEncodedRenderPass(EncodingState& state, const BeginRenderPassCommand& beginPass);

  /// Binds a recorded pipeline plus the encoder state it carries.
  /// @param state Encoding state.
  /// @param setPipeline Recorded command.
  Status encodeSetPipeline(EncodingState& state, const SetPipelineCommand& setPipeline);

  /// Uploads \p group's declared buffer lengths into the reserved argument slot of every stage
  /// the active encoder has, skipping the upload when that group's table is already bound.
  /// @param state Encoder state for the pass being recorded.
  /// @param group Bind group whose declared lengths are uploaded.
  /// @param groupId Identity of \p group, used to skip a redundant upload.
  void encodeBufferLengths(EncodingState& state, const BindGroupRecord& group,
                           const ResourceIdentity& groupId);

  /// Binds one buffer entry to the stages its layout entry declares.
  /// @param state Encoding state.
  /// @param entry Bind group entry.
  /// @param bufferBinding Buffer binding carried by the entry.
  /// @param visibility Stages the layout entry declares.
  Status encodeBufferBinding(EncodingState& state, const BindGroupEntry& entry,
                             const BufferBinding& bufferBinding, ShaderStage visibility);

  /// Binds one texture view entry to the stages its layout entry declares.
  /// @param state Encoding state.
  /// @param entry Bind group entry.
  /// @param viewBinding Texture view binding carried by the entry.
  /// @param visibility Stages the layout entry declares.
  Status encodeTextureBinding(EncodingState& state, const BindGroupEntry& entry,
                              const TextureViewBinding& viewBinding, ShaderStage visibility);

  /// Binds one sampler entry to the stages its layout entry declares.
  /// @param state Encoding state.
  /// @param entry Bind group entry.
  /// @param samplerBinding Sampler binding carried by the entry.
  /// @param visibility Stages the layout entry declares.
  Status encodeSamplerBinding(EncodingState& state, const BindGroupEntry& entry,
                              const SamplerBinding& samplerBinding, ShaderStage visibility);

  /// Binds one bind group entry, looking its stage visibility up in the layout snapshot.
  /// @param state Encoding state.
  /// @param layout Layout snapshot the group was created against.
  /// @param entry Bind group entry.
  Status encodeBindGroupEntry(EncodingState& state, const BindGroupLayoutDescriptor& layout,
                              const BindGroupEntry& entry);

  /// Binds every entry of a recorded bind group.
  /// @param state Encoding state.
  /// @param setBindGroup Recorded command.
  Status encodeSetBindGroup(EncodingState& state, const SetBindGroupCommand& setBindGroup);

  /// Binds a recorded vertex buffer.
  /// @param state Encoding state.
  /// @param setVertexBuffer Recorded command.
  Status encodeSetVertexBuffer(EncodingState& state, const SetVertexBufferCommand& setVertexBuffer);

  /// Retains a recorded index buffer binding for the next indexed draw.
  /// @param state Encoding state.
  /// @param setIndexBuffer Recorded command.
  Status encodeSetIndexBuffer(EncodingState& state, const SetIndexBufferCommand& setIndexBuffer);

  /// Sets an explicit scissor rectangle.
  /// @param state Encoding state.
  /// @param setScissor Recorded command.
  Status encodeSetScissorRect(EncodingState& state, const SetScissorRectCommand& setScissor);

  /// Sets an explicit viewport.
  /// @param state Encoding state.
  /// @param setViewport Recorded command.
  Status encodeSetViewport(EncodingState& state, const SetViewportCommand& setViewport);

  /// Issues a draw with the bound pipeline's topology.
  /// @param state Encoding state.
  /// @param draw Recorded command.
  Status encodeDraw(EncodingState& state, const DrawCommand& draw);

  /// Issues an indexed draw from the retained index binding with the bound pipeline's topology.
  /// @param state Encoding state.
  /// @param draw Recorded command.
  Status encodeDrawIndexed(EncodingState& state, const DrawIndexedCommand& draw);

  /// Closes the active render encoder.
  /// @param state Encoding state.
  Status encodeEndRenderPass(EncodingState& state);

  /// Records a texture-to-buffer copy on a blit encoder.
  /// @param state Encoding state.
  /// @param copy Recorded command.
  Status encodeCopyTextureToBuffer(EncodingState& state, const CopyTextureToBufferCommand& copy);
  Status encodeCopyTextureToTexture(EncodingState& state, const CopyTextureToTextureCommand& copy);

  /// Encodes a render-pass command, or returns empty when \p command is not one.
  /// @param state Encoding state. @param command Recorded command.
  std::optional<Status> encodeRenderCommand(EncodingState& state, const Command& command);

  /// Opens a compute encoder for a recorded pass.
  /// @param state Encoding state.
  Status beginEncodedComputePass(EncodingState& state);

  /// Binds a recorded compute pipeline and records its threadgroup shape.
  /// @param state Encoding state. @param setPipeline Recorded command.
  Status encodeSetComputePipeline(EncodingState& state,
                                  const SetComputePipelineCommand& setPipeline);

  /// Issues a dispatch with the bound pipeline's threadgroup shape.
  /// @param state Encoding state. @param dispatch Recorded command.
  Status encodeDispatchWorkgroups(EncodingState& state, const DispatchWorkgroupsCommand& dispatch);

  /// Closes the active compute encoder.
  /// @param state Encoding state.
  Status encodeEndComputePass(EncodingState& state);

  /// Encodes a compute-pass command, or returns empty when \p command is not one.
  /// @param state Encoding state. @param command Recorded command.
  std::optional<Status> encodeComputeCommand(EncodingState& state, const Command& command);

  /// Encodes a copy command, or returns empty when \p command is not one.
  /// @param state Encoding state. @param command Recorded command.
  std::optional<Status> encodeCopyCommand(EncodingState& state, const Command& command);

  /// Encodes one recorded command.
  /// @param state Encoding state.
  /// @param command Recorded command.
  Status encodeCommand(EncodingState& state, const Command& command);

  /// Attaches a completion handler to every command buffer of a submission; the last of them to
  /// run publishes the submission's completion, failed when any buffer reported an error.
  /// @param states Encoding states of the submission's command buffers, in commit order.
  /// @param submissionSerial Serial assigned to this submission.
  void attachCompletionHandler(std::span<EncodingState> states, uint64_t submissionSerial);

  /// Set by \ref MetalDevice::failNextSubmissionForTest; consumed by the next submission.
  bool failNextSubmission = false;
  /// Index of the buffer that fails, or the last one when absent.
  std::optional<size_t> failedCommandBufferIndex;
  /// Set by \ref MetalDevice::holdNextCompletionForTest; consumed by the next submission.
  bool holdNextCompletion = false;
  /// Longest a present waits for its frame's work without progress; see
  /// \ref MetalDevice::setPresentCompletionTimeoutForTest.
  double presentCompletionTimeoutSeconds = kPresentCompletionTimeoutSeconds;
  /// Longest a submission waits for room without progress; see
  /// \ref MetalDevice::setSubmissionStallTimeoutForTest.
  double submissionStallTimeoutSeconds = kSubmissionStallTimeoutSeconds;
  /// Longest a submission waits for room in all; see \ref MetalDevice::setSubmissionWaitCapForTest.
  double submissionWaitCapSeconds = kSubmissionWaitCapSeconds;
  /// Submissions that waited for room; see \ref MetalDevice::commandBufferRoomWaitsForTest.
  std::atomic<uint64_t> commandBufferRoomWaits{0};
  /// Looks serial waits took at completion state; see \ref MetalDevice::serialWaitLooksForTest.
  std::atomic<uint64_t> serialWaitLooks{0};

  /// Whether resources are built for unified memory; decides every storage mode below.
  bool unifiedMemory = true;
  uint64_t hostWritePublishCount = 0;    //!< Host ranges published to the device copy.
  uint64_t deviceWritePublishCount = 0;  //!< Submissions that published back to the host copy.

  /// Storage mode for a resource the host reads or writes.
  ///
  /// Shared is right only where the two processors address one copy. Where they do not, Managed
  /// keeps a copy on each side, and each side's changes have to be published to the other
  /// explicitly - which is what the didModifyRange and synchronizeResource steps below do.
  MTL::StorageMode hostVisibleStorageMode() const {
    return unifiedMemory ? MTL::StorageModeShared : MTL::StorageModeManaged;
  }

  /// Whether host-visible resources need explicit publication in both directions.
  bool needsExplicitHostCoherency() const { return !unifiedMemory; }

  /// Records a GPU-written buffer whose host copy must be current after completion.
  void requireHostSync(EncodingState& state, MTL::Buffer* buffer);

  /// Publishes the GPU-written buffers needed by the host, once per distinct buffer.
  /// @param state Encoding state.
  Status encodeHostCoherencySync(EncodingState& state);

  /// Encodes all queued writes ahead of this submission without submitting separate work.
  Status encodePendingWrites(EncodingState& state);

  /**
   * Waits until committing \p buffers more command buffers keeps at most
   * \ref MetalDevice::kMaxCommandBuffersInFlight uncompleted. Returns at once when that already
   * holds, which is every ordinary frame.
   *
   * The wait gives up once neither this device nor a producer its outstanding work waits on has
   * made progress for \ref submissionStallTimeoutSeconds, measured from that progress, or once it
   * has lasted \ref submissionWaitCapSeconds in all. It then declares the root lost, attributed
   * to the queue wait, before refusing the submission. A loss declared over the root during the
   * wait ends it at once.
   *
   * @param device Device submitting, whose root's loss condition the wait observes.
   * @param submissionSerial Serial the submission is about to be committed under.
   * @param buffers Command buffers the submission carries.
   */
  Status waitForCommandBufferRoom(const MetalDevice& device, uint64_t submissionSerial,
                                  uint64_t buffers);

  /// The latest progress among this device and the producers its uncompleted submissions wait on.
  /// A producer counts until it completes the serial a submission waits for, and that completion
  /// counts as it is first seen; the producer's later work is unrelated to this device. Requires
  /// \ref CompletionState::watermarkMutex of \ref completionState.
  std::chrono::steady_clock::time_point latestProgressLocked();

  /// How \ref waitWhileProgressing ended.
  enum class ProgressWaitEnd : uint8_t {
    Met,      //!< The condition was met.
    Failed,   //!< The condition can no longer be met: the root is lost or the work failed.
    Stalled,  //!< Nothing the wait depends on made progress for the stall bound.
    Capped,   //!< The wait lasted its cap in all.
  };

  /**
   * Waits until \p settled reports an outcome, giving up once \ref latestProgressLocked is
   * \p stallBound in the past, or once the wait has lasted \p cap. The one progress clock every
   * wait on this device's work measures a stall by: a stall is judged from the last progress,
   * not from the start of the wait, so a new wait on work that has already stopped does not
   * restart it.
   *
   * Sleeps on \ref CompletionState::completionAdvanced, which a command buffer completing, a
   * serial being published and a declared loss notify. A producer's progress is sampled at each
   * wake rather than waking the wait: this device's own completions notify it, and otherwise it
   * wakes at the deadline and looks again before giving up.
   *
   * @param lock Lock held on \ref CompletionState::watermarkMutex of \ref completionState.
   * @param settled Returns true once the condition is met, false once it can no longer be, and
   *   nothing while it is pending. Called with \p lock held.
   * @param stallBound Longest the wait may see no progress.
   * @param cap Longest the wait may last in all, or nothing for no limit.
   * @param waitStart When the wait started, which \p cap is measured from.
   */
  template <typename Settled>
  ProgressWaitEnd waitWhileProgressing(std::unique_lock<std::mutex>& lock, Settled&& settled,
                                       std::chrono::steady_clock::duration stallBound,
                                       std::optional<std::chrono::steady_clock::duration> cap,
                                       std::chrono::steady_clock::time_point waitStart) {
    using Clock = std::chrono::steady_clock;
    for (;;) {
      if (const std::optional<bool> outcome = settled()) {
        return *outcome ? ProgressWaitEnd::Met : ProgressWaitEnd::Failed;
      }
      const Clock::time_point progressAt = latestProgressLocked();
      const Clock::time_point now = completionState->now();
      if (cap.has_value() && now - waitStart >= *cap) {
        return ProgressWaitEnd::Capped;
      }
      if (now - progressAt >= stallBound) {
        return ProgressWaitEnd::Stalled;
      }
      const Clock::time_point stallDeadline = progressAt + stallBound;
      completionState->sleepUntilLocked(
          lock, now, cap.has_value() ? std::min(stallDeadline, waitStart + *cap) : stallDeadline);
    }
  }

  /// Drops the records of submissions that have completed from \ref outstandingSources.
  void pruneOutstandingSources();

  /// Creates a command buffer and encodes its optional pause, and the queued uploads when this
  /// is the submission's first buffer.
  /// @param state Encoding state. @param encodeQueuedWrites Whether to encode the queued uploads.
  Status beginSubmission(EncodingState& state, bool encodeQueuedWrites);

  /// Encodes one submitted command buffer into its own native command buffer, leaving it
  /// un-committed.
  /// @param state Encoding state. @param commands Commands to encode, in recording order.
  /// @param encodeQueuedWrites Whether to encode the queued uploads ahead of \p commands.
  Status encodeSubmittedCommandBuffer(EncodingState& state, std::span<const Command> commands,
                                      bool encodeQueuedWrites);

  /// Copies host bytes into an idle buffer and publishes managed-memory changes.
  void writeIdleBuffer(MTL::Buffer* buffer, uint64_t offsetBytes, std::span<const uint8_t> bytes);

  /// Applies queued writes after this buffer's GPU uses have completed.
  void flushIdleBufferWrites(MTL::Buffer* buffer);

  /// Records upload-only resource uses and consumes a successfully submitted upload batch.
  void didSubmitWrites(uint64_t submissionSerial);

  std::vector<std::unique_ptr<MetalSurface>> surfaces;  //!< Surface slots.
  /// Texture slot each surface's acquired frame occupies, empty while it holds none.
  std::vector<std::optional<uint32_t>> surfaceTextureSlots;

  /// The surface at \p slotIndex, or null when that slot holds none.
  /// @param slotIndex Surface slot.
  MetalSurface* surfaceAt(uint32_t slotIndex) const {
    return slotIndex < surfaces.size() ? surfaces[slotIndex].get() : nullptr;
  }

  /// Forgets the texture slot a surface's frame occupied, clearing the slot itself only while it
  /// still names \p frameTexture - the caller may have destroyed the frame's handle already, and
  /// the runtime hands a released slot to the next texture.
  /// @param slotIndex Surface slot. @param frameTexture Texture the frame handed out, or null.
  void releaseFrameTextureSlot(uint32_t slotIndex, const MTL::Texture* frameTexture);
};

uint32_t MetalDevice::MaxTextureDimension2DFor(GpuFamilies families) {
  const uint32_t familyLimit = (families.mac || families.apple3OrLater) ? 16384u : 8192u;
  return std::min(familyLimit, kMaxTextureDimension);
}

std::optional<MetalDevice::SystemCapabilities> MetalDevice::QuerySystemCapabilities() {
  const ScopedAutoreleasePool autoreleasePool;
  NS::SharedPtr<MTL::Device> device = NS::TransferPtr(MTL::CreateSystemDefaultDevice());
  if (!device) {
    return std::nullopt;
  }
  // Metal reports no texture limit directly; its feature set tables give it per GPU family.
  GpuFamilies families;
#if TARGET_OS_OSX
  // Every Metal device on macOS is in a Mac family. That is a fact of the platform, so it is not
  // asked of the device, whose first Mac family symbol is deprecated.
  families.mac = true;
#endif
  families.apple3OrLater = device->supportsFamily(MTL::GPUFamilyApple3);
  return SystemCapabilities{.maxTextureDimension2D = MaxTextureDimension2DFor(families)};
}

std::unique_ptr<MetalDevice> MetalDevice::Create(MemoryModel memoryModel,
                                                 uint64_t uploadStagingByteBudget,
                                                 std::chrono::milliseconds unalignedWriteTimeout,
                                                 std::shared_ptr<DeviceLostState> lostState) {
  const ScopedAutoreleasePool autoreleasePool;
  if (uploadStagingByteBudget == 0 || unalignedWriteTimeout < std::chrono::milliseconds::zero() ||
      unalignedWriteTimeout > std::chrono::seconds(5)) {
    return nullptr;
  }
  NS::SharedPtr<MTL::Device> device = NS::TransferPtr(MTL::CreateSystemDefaultDevice());
  if (!device) {
    return nullptr;
  }

  std::unique_ptr<MetalDevice> result(new MetalDevice());
  result->impl_->uploadStagingByteBudget = uploadStagingByteBudget;
  result->impl_->unalignedWriteTimeout = unalignedWriteTimeout;
  // Ask the device rather than assuming. On a unified-memory device the CPU and GPU address one
  // copy of a shared resource and nothing has to be moved between them; on a device without it,
  // a shared resource is not the same bytes on both sides, and reading GPU output through the
  // CPU pointer without synchronizing returns whatever the host copy last held - which is zeros
  // for a buffer nothing ever wrote from the host.
  result->impl_->unifiedMemory = memoryModel == MemoryModel::Detected && device->hasUnifiedMemory();
  if (!lostState) {
    lostState = std::make_shared<DeviceLostState>();
  }
  result->impl_->completionState->completionEvent = NS::TransferPtr(device->newSharedEvent());
  if (!result->impl_->completionState->completionEvent) {
    return nullptr;
  }
  result->impl_->device = std::move(device);
  result->impl_->completionState->rootLoss = lostState;
  lostState->addLossRelease(result->impl_->completionState);
  result->adoptLostState(std::move(lostState));
  return result;
}

/// Holds the device's \ref details::ExclusiveUseCheck for the rest of the enclosing entry point.
#define DONNER_METAL_DEVICE_ENTRY()                           \
  const details::ExclusiveUseCheck::Scope exclusiveUseScope = \
      enterExclusiveUse("MetalDevice", __func__)

bool MetalDevice::usesUnifiedMemoryForTest() const {
  return impl_->unifiedMemory;
}

uint64_t MetalDevice::hostWritePublishCountForTest() const {
  DONNER_METAL_DEVICE_ENTRY();
  return impl_->hostWritePublishCount;
}

uint64_t MetalDevice::deviceWritePublishCountForTest() const {
  DONNER_METAL_DEVICE_ENTRY();
  return impl_->deviceWritePublishCount;
}

MetalDevice::MetalDevice() : impl_(std::make_unique<Impl>()) {}

MetalDevice::WriteStats MetalDevice::writeStatsForTest() const {
  DONNER_METAL_DEVICE_ENTRY();
  return WriteStats{impl_->pendingWrites.size(),
                    impl_->completionState->inFlightStagingBytes.load(std::memory_order_acquire),
                    impl_->pendingStagingBytes,
                    impl_->stagingAllocations,
                    impl_->submittedUploadBatches,
                    impl_->unalignedWriteWaits};
}

Status MetalDevice::pauseSubmissionsForTest() {
  DONNER_METAL_DEVICE_ENTRY();
  const ScopedAutoreleasePool autoreleasePool;
  if (impl_->submissionGate) {
    return GpuError{GpuErrorType::InvalidState, "a Metal submission pause is already active"};
  }
  impl_->submissionGate = NS::TransferPtr(impl_->device->newSharedEvent());
  if (!impl_->submissionGate) {
    return GpuError{GpuErrorType::Unsupported, "Metal shared events are unavailable"};
  }
  impl_->submissionGateTickets = 0;
  return OkStatus();
}

void MetalDevice::resumeSubmissionsForTest() {
  // Callable from a helper thread while the owner thread waits on paused work.
  const ScopedAutoreleasePool autoreleasePool;
  if (impl_->submissionGate) {
    impl_->submissionGate->setSignaledValue(std::numeric_limits<uint64_t>::max());
    impl_->submissionGate.reset();
  }
}

void MetalDevice::failNextSubmissionForTest(std::optional<size_t> commandBufferIndex) {
  DONNER_METAL_DEVICE_ENTRY();
  impl_->failNextSubmission = true;
  impl_->failedCommandBufferIndex = commandBufferIndex;
}

void MetalDevice::holdNextCompletionForTest() {
  DONNER_METAL_DEVICE_ENTRY();
  impl_->holdNextCompletion = true;
}

void MetalDevice::setBeforeQueueSubmitHookForTest(std::function<void()> hook) {
  DONNER_METAL_DEVICE_ENTRY();
  impl_->beforeQueueSubmitHookForTest = std::move(hook);
}

bool MetalDevice::ChecksExclusiveUseForTest() {
  return Device::ChecksExclusiveUseForTest();
}

void MetalDevice::setPresentCompletionTimeoutForTest(std::chrono::milliseconds timeout) {
  DONNER_METAL_DEVICE_ENTRY();
  impl_->presentCompletionTimeoutSeconds = timeout > std::chrono::milliseconds::zero()
                                               ? std::chrono::duration<double>(timeout).count()
                                               : kPresentCompletionTimeoutSeconds;
}

void MetalDevice::releasePausedCommandBuffersForTest(uint64_t count) {
  const ScopedAutoreleasePool autoreleasePool;
  MTL::SharedEvent* gate = impl_->submissionGate.get();
  if (gate != nullptr && count > gate->signaledValue()) {
    gate->setSignaledValue(count);
  }
}

void MetalDevice::setSubmissionStallTimeoutForTest(std::chrono::milliseconds timeout) {
  DONNER_METAL_DEVICE_ENTRY();
  impl_->submissionStallTimeoutSeconds = timeout > std::chrono::milliseconds::zero()
                                             ? std::chrono::duration<double>(timeout).count()
                                             : kSubmissionStallTimeoutSeconds;
}

void MetalDevice::setSubmissionWaitCapForTest(std::chrono::milliseconds timeout) {
  DONNER_METAL_DEVICE_ENTRY();
  impl_->submissionWaitCapSeconds = timeout > std::chrono::milliseconds::zero()
                                        ? std::chrono::duration<double>(timeout).count()
                                        : kSubmissionWaitCapSeconds;
}

TestProgressClock::TestProgressClock() : ticks_(Clock::now().time_since_epoch().count()) {}

TestProgressClock::Clock::time_point TestProgressClock::now() const {
  return Clock::time_point(Clock::duration(ticks_.load(std::memory_order_acquire)));
}

void TestProgressClock::advance(Clock::duration duration) {
  if (duration > Clock::duration::zero()) {
    ticks_.fetch_add(duration.count(), std::memory_order_acq_rel);
  }
  std::vector<std::function<void()>> wakers;
  {
    std::lock_guard<std::mutex> lock(wakersMutex_);
    wakers = wakers_;
  }
  for (const std::function<void()>& wake : wakers) {
    wake();
  }
}

void TestProgressClock::addWaker(std::function<void()> wake) {
  std::lock_guard<std::mutex> lock(wakersMutex_);
  wakers_.push_back(std::move(wake));
}

Status MetalDevice::setProgressClockForTest(std::shared_ptr<TestProgressClock> clock) {
  DONNER_METAL_DEVICE_ENTRY();
  if (clock == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "a progress clock for a test cannot be null"};
  }
  if (lastSubmittedSerial() != 0) {
    return GpuError{GpuErrorType::InvalidState,
                    "a progress clock for a test must be installed before the first submission"};
  }
  CompletionState& state = *impl_->completionState;
  {
    std::lock_guard<std::mutex> lock(state.watermarkMutex);
    if (state.testClock != nullptr) {
      return GpuError{GpuErrorType::InvalidState,
                      "a progress clock for a test is already installed on this device"};
    }
    state.testClock = clock;
  }
  // The wait sleeps under the watermark lock, so an advance that takes the lock to notify cannot
  // fall between a wait's look and its sleep.
  clock->addWaker([weakState = std::weak_ptr<CompletionState>(impl_->completionState)] {
    if (const std::shared_ptr<CompletionState> woken = weakState.lock()) {
      std::lock_guard<std::mutex> lock(woken->watermarkMutex);
      woken->completionAdvanced.notify_all();
    }
  });
  return OkStatus();
}

std::optional<std::chrono::steady_clock::time_point> MetalDevice::lastPendingWaitLookForTest()
    const {
  const std::chrono::steady_clock::rep ticks =
      impl_->completionState->pendingWaitLookTicks.load(std::memory_order_acquire);
  if (ticks == std::numeric_limits<std::chrono::steady_clock::rep>::min()) {
    return std::nullopt;
  }
  return std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(ticks));
}

uint64_t MetalDevice::commandBufferRoomWaitsForTest() const {
  return impl_->commandBufferRoomWaits.load(std::memory_order_acquire);
}

uint64_t MetalDevice::serialWaitLooksForTest() const {
  return impl_->serialWaitLooks.load(std::memory_order_acquire);
}

uint64_t MetalDevice::commandBuffersCompletedForTest() const {
  return impl_->completionState->commandBuffersCompleted.load(std::memory_order_acquire);
}

uint64_t MetalDevice::commandBuffersInFlightForTest() const {
  CompletionState& state = *impl_->completionState;
  std::lock_guard<std::mutex> lock(state.watermarkMutex);
  return state.buffersOutstanding;
}

void MetalDevice::releaseHeldCompletionForTest() {
  const ScopedAutoreleasePool autoreleasePool;
  CompletionState& state = *impl_->completionState;
  std::optional<ParkedCompletion> parked;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.heldSerial.reset();
    parked = std::exchange(state.parked, std::nullopt);
  }
  if (parked.has_value()) {
    PublishCompletion(state, parked->serial, parked->error.get(), parked->uploadBytes,
                      parked->payloadBytes);
  }
}

bool MetalDevice::waitForCompletionHandlersForTest(uint64_t count, double timeoutSeconds) const {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                            std::chrono::duration<double>(timeoutSeconds));
  while (impl_->completionState->handlersRun.load(std::memory_order_acquire) < count) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

MetalDevice::~MetalDevice() {
  const ScopedAutoreleasePool autoreleasePool;
  resumeSubmissionsForTest();
  // Wait for in-flight submissions so deferred destructions drain before Impl teardown releases
  // the remaining Metal objects. The wait lasts as long as the work keeps progressing, however
  // long its backlog. On a stall (a hung submission), or at once when the root is already lost,
  // teardown proceeds anyway: Metal itself retains every resource referenced by a committed
  // command buffer until it completes, so releasing our references cannot free memory the GPU
  // is still using.
  if (lastSubmittedSerial() > completedSerial()) {
    (void)waitForSerialUnlessStalled(lastSubmittedSerial(), kTeardownStallTimeout);
  }
#ifndef NDEBUG
  // Once every submission is published complete on a root that is not lost, every command buffer
  // has been counted back out of the backstop.
  if (!isLost() && completedSerial() >= lastSubmittedSerial()) {
    CompletionState& state = *impl_->completionState;
    std::lock_guard<std::mutex> lock(state.watermarkMutex);
    assert(state.buffersOutstanding == 0 &&
           "a Metal command buffer completed without being counted back out");
  }
#endif
  poll();
  // Inside the pool, so whatever releasing the backend state's Metal objects autoreleases drains
  // here rather than in the calling thread's pool.
  impl_.reset();
}

uint64_t MetalDevice::completedSerial() const {
  DONNER_METAL_DEVICE_ENTRY();
  return impl_->completionState->completedSerial.load(std::memory_order_acquire);
}

bool MetalDevice::onWaitForSerial(uint64_t serial, double timeoutSeconds) {
  CompletionState& state = *impl_->completionState;
  const auto deadline =
      state.now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                        std::chrono::duration<double>(timeoutSeconds));
  // Each change that can end the wait notifies under this lock: a serial published, or a loss
  // declared over the root, which a failure always declares before it sets the error flag.
  std::unique_lock<std::mutex> lock(state.watermarkMutex);
  for (;;) {
    impl_->serialWaitLooks.fetch_add(1, std::memory_order_release);
    // Completion is read before the error flag: a handler publishes a failure before it advances
    // the serial, so a serial seen complete here brings its failure with it, and failed work can
    // never read as finished.
    const bool completed = state.completedSerial.load(std::memory_order_acquire) >= serial;
    if (state.hadError.load(std::memory_order_acquire)) {
      return false;
    }
    if (completed) {
      return true;
    }
    // A root any device over it declared lost will not finish this work: say so now rather than
    // spend the budget, which is also what keeps teardown after a hang from waiting it out.
    if (isLost()) {
      return false;
    }
    const auto now = state.now();
    if (now >= deadline) {
      return false;
    }
    state.sleepUntilLocked(lock, now, deadline);
  }
}

SerialWaitResult MetalDevice::onWaitForSerialUnlessStalled(uint64_t serial,
                                                           std::chrono::milliseconds stallBound) {
  using Clock = std::chrono::steady_clock;
  CompletionState& state = *impl_->completionState;
  const Clock::time_point waitStart = state.now();
  impl_->pruneOutstandingSources();
  Impl::ProgressWaitEnd end = Impl::ProgressWaitEnd::Failed;
  {
    std::unique_lock<std::mutex> lock(state.watermarkMutex);
    end = impl_->waitWhileProgressing(
        lock,
        [&]() -> std::optional<bool> {
          // In the order onWaitForSerial reads them, for the reasons given there.
          const bool completed = state.completedSerial.load(std::memory_order_acquire) >= serial;
          if (state.hadError.load(std::memory_order_acquire)) {
            return false;
          }
          if (completed) {
            return true;
          }
          if (isLost()) {
            return false;
          }
          return std::nullopt;
        },
        stallBound, std::nullopt, waitStart);
  }
  const auto waited =
      std::chrono::duration_cast<std::chrono::milliseconds>(state.now() - waitStart);
  switch (end) {
    case Impl::ProgressWaitEnd::Met: return {SerialWaitEnd::Completed, waited};
    case Impl::ProgressWaitEnd::Stalled:
    case Impl::ProgressWaitEnd::Capped: return {SerialWaitEnd::Stalled, waited};
    case Impl::ProgressWaitEnd::Failed: break;
  }
  return {SerialWaitEnd::Failed, waited};
}

std::optional<std::chrono::steady_clock::time_point> MetalDevice::onLastProgress() {
  impl_->pruneOutstandingSources();
  std::lock_guard<std::mutex> lock(impl_->completionState->watermarkMutex);
  return impl_->latestProgressLocked();
}

Result<std::vector<uint8_t>> MetalDevice::readBackBuffer(const Buffer& buffer) {
  DONNER_METAL_DEVICE_ENTRY();
  const ScopedAutoreleasePool autoreleasePool;
  // Full handle validation (null, device identity, AND generation) through the base class, so a
  // stale handle whose slot was reused cannot read the replacement buffer.
  if (Status status = validateBufferHandleForBackend(buffer); status.hasError()) {
    return std::move(status).error();
  }
  MTL::Buffer* metalBuffer = GetSlot(impl_->buffers, buffer.slotIndex());
  if (metalBuffer == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("buffer handle (slot {}) does not name a live Metal buffer",
                                buffer.slotIndex())};
  }

  const uint8_t* contents = static_cast<const uint8_t*>(metalBuffer->contents());
  return std::vector<uint8_t>(contents, contents + metalBuffer->length());
}

Result<MetalDevice::NativeTextureUsage> MetalDevice::textureUsageForTest(
    const Texture& texture) const {
  DONNER_METAL_DEVICE_ENTRY();
  const ScopedAutoreleasePool autoreleasePool;
  if (Status status = validateTextureHandleForBackend(texture); status.hasError()) {
    return std::move(status).error();
  }
  MTL::Texture* nativeTexture = GetSlot(impl_->textures, texture.slotIndex());
  if (nativeTexture == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle, "texture does not name a live Metal allocation"};
  }
  const MTL::TextureUsage usage = nativeTexture->usage();
  return NativeTextureUsage{(usage & MTL::TextureUsageShaderRead) != 0,
                            (usage & MTL::TextureUsageShaderWrite) != 0,
                            (usage & MTL::TextureUsageRenderTarget) != 0};
}

std::string MetalDevice::lastErrorForTest() const {
  CompletionState& state = *impl_->completionState;
  std::lock_guard<std::mutex> lock(state.mutex);
  return state.errorMessage;
}

Status MetalDevice::onCreateBuffer(uint32_t slotIndex, const BufferDescriptor& descriptor) {
  const ScopedAutoreleasePool autoreleasePool;
  const MTL::ResourceOptions bufferOptions =
      impl_->unifiedMemory ? MTL::ResourceStorageModeShared : MTL::ResourceStorageModeManaged;
  NS::SharedPtr<MTL::Buffer> buffer =
      NS::TransferPtr(impl_->device->newBuffer(descriptor.byteSize, bufferOptions));
  if (!buffer) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("Metal buffer allocation of {} bytes failed for '{}'",
                                descriptor.byteSize, std::string_view(descriptor.label))};
  }

  SetSlot(impl_->buffers, slotIndex, std::move(buffer));
  SetSlot(impl_->bufferUploadSerials, slotIndex, uint64_t{0});
  return OkStatus();
}

Status MetalDevice::onCreateTexture(uint32_t slotIndex, const TextureDescriptor& descriptor) {
  const ScopedAutoreleasePool autoreleasePool;
  MTL::TextureDescriptor* textureDescriptor = MTL::TextureDescriptor::texture2DDescriptor(
      ToMtlPixelFormat(descriptor.format), descriptor.size.width, descriptor.size.height,
      /*mipmapped=*/false);

  MTL::TextureUsage usage = 0;
  if (HasAllFlags(descriptor.usage, TextureUsage::RenderAttachment)) {
    usage |= MTL::TextureUsageRenderTarget;
  }
  if (HasAllFlags(descriptor.usage, TextureUsage::Sampled)) {
    usage |= MTL::TextureUsageShaderRead;
  }
  if (HasAllFlags(descriptor.usage, TextureUsage::StorageBinding)) {
    usage |= MTL::TextureUsageShaderWrite;
  }
  textureDescriptor->setUsage(usage);
  // Host-visible either way: render targets and storage textures are read back through blits
  // into host-visible buffers, and on a device without unified memory that means a managed
  // texture whose GPU-side changes are published before the host reads them.
  textureDescriptor->setStorageMode(impl_->hostVisibleStorageMode());

  NS::SharedPtr<MTL::Texture> texture =
      NS::TransferPtr(impl_->device->newTexture(textureDescriptor));
  if (!texture) {
    return GpuError{
        GpuErrorType::InvalidState,
        std::format("Metal texture allocation ({}x{}) failed for '{}'", descriptor.size.width,
                    descriptor.size.height, std::string_view(descriptor.label))};
  }

  SetSlot(impl_->textures, slotIndex, std::move(texture));
  SetSlot(impl_->textureUploadSerials, slotIndex, uint64_t{0});
  return OkStatus();
}

BackendDeviceIdentity MetalDevice::backendDeviceIdentity() const {
  return {&kMetalTextureShareFamily, impl_->device.get()};
}

Result<BackendTextureExport> MetalDevice::onExportTexture(uint32_t slotIndex) {
  const ScopedAutoreleasePool autoreleasePool;
  MTL::Texture* texture = GetSlot(impl_->textures, slotIndex);
  if (texture == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("texture slot {} has no Metal texture to export", slotIndex)};
  }
  if (impl_->exportCompletion == nullptr) {
    impl_->exportCompletion = std::make_shared<MetalSubmissionCompletion>(impl_->completionState);
  }
  BackendTextureExport exported;
  exported.backing =
      std::make_shared<const MetalExportedTexture>(NS::RetainPtr(texture), impl_->completionState);
  // Each runtime device submits to its own command queue, and nothing orders one queue's work
  // after another's, so a consumer's command buffer waits on the GPU for this device's
  // completion event to reach the serial it reads after. The event is signalled for failed work
  // and on a loss of this device's root as well, so the runtime orders on the device only a
  // consumer that shares that root's loss condition; any other consumer waits on the host.
  exported.ordering = SourceOrdering::WaitOnDevice;
  exported.completion = impl_->exportCompletion;
  // An upload carried by a submission that never named the texture is recorded only here.
  exported.contentSerial = GetSlot(impl_->textureUploadSerials, slotIndex);
  exported.writePending = impl_->hasPendingWrite(nullptr, texture);
  return exported;
}

Status MetalDevice::onRegisterTexture(uint32_t slotIndex, const ExportedTextureBacking& backing) {
  const ScopedAutoreleasePool autoreleasePool;
  MTL::Texture* texture = static_cast<const MetalExportedTexture&>(backing).texture();
  // Metal accepts a texture only in command buffers of the device object that created it.
  if (texture == nullptr || texture->device() != impl_->device.get()) {
    return GpuError{GpuErrorType::DeviceMismatch,
                    "registerTexture: the Metal texture belongs to a different MTLDevice"};
  }
  SetSlot(impl_->textures, slotIndex, NS::RetainPtr(texture));
  SetSlot(impl_->textureUploadSerials, slotIndex, uint64_t{0});
  return OkStatus();
}

bool MetalDevice::onTextureWritePending(uint32_t slotIndex) const {
  const ScopedAutoreleasePool autoreleasePool;
  return impl_->hasPendingWrite(nullptr, GetSlot(impl_->textures, slotIndex));
}

Status MetalDevice::onCreateTextureView(uint32_t slotIndex, uint32_t textureSlotIndex,
                                        const TextureViewDescriptor& descriptor) {
  // Views cover the whole texture, so the backend records only the view -> texture mapping and
  // binds the underlying texture wherever the view is consumed.
  (void)descriptor;
  SetSlot(impl_->textureViewToTexture, slotIndex, std::optional<uint32_t>(textureSlotIndex));
  return OkStatus();
}

Status MetalDevice::onCreateSampler(uint32_t slotIndex, const SamplerDescriptor& descriptor) {
  const ScopedAutoreleasePool autoreleasePool;
  const NS::SharedPtr<MTL::SamplerDescriptor> samplerDescriptor =
      NS::TransferPtr(MTL::SamplerDescriptor::alloc()->init());
  samplerDescriptor->setMinFilter(ToMtlFilter(descriptor.minFilter));
  samplerDescriptor->setMagFilter(ToMtlFilter(descriptor.magFilter));
  samplerDescriptor->setSAddressMode(ToMtlAddressMode(descriptor.addressModeU));
  samplerDescriptor->setTAddressMode(ToMtlAddressMode(descriptor.addressModeV));

  NS::SharedPtr<MTL::SamplerState> sampler =
      NS::TransferPtr(impl_->device->newSamplerState(samplerDescriptor.get()));
  if (!sampler) {
    return GpuError{
        GpuErrorType::InvalidState,
        std::format("Metal sampler creation failed for '{}'", std::string_view(descriptor.label))};
  }

  SetSlot(impl_->samplers, slotIndex, std::move(sampler));
  return OkStatus();
}

Status MetalDevice::onCreateBindGroupLayout(uint32_t slotIndex,
                                            const BindGroupLayoutDescriptor& descriptor) {
  for (const BindGroupLayoutEntry& entry : descriptor.entries) {
    const bool invalidBuffer = (entry.type == BindingType::UniformBuffer ||
                                entry.type == BindingType::ReadOnlyStorageBuffer) &&
                               entry.binding >= shader::kMslBufferBindingCount;
    const bool invalidSampler = entry.type == BindingType::FilteringSampler &&
                                entry.binding >= shader::kMslSamplerBindingCount;
    if (invalidBuffer || invalidSampler) {
      return GpuError{GpuErrorType::Unsupported,
                      std::format("Metal {} binding {} exceeds the native argument table",
                                  invalidBuffer ? "buffer" : "sampler", entry.binding)};
    }
  }
  SetSlot(impl_->bindGroupLayouts, slotIndex, std::optional<BindGroupLayoutDescriptor>(descriptor));
  return OkStatus();
}

Status MetalDevice::onCreateBindGroup(uint32_t slotIndex, const BindGroupDescriptor& descriptor) {
  // The base class validated the layout reference before this hook, so the slot lookup cannot
  // miss; the descriptor is snapshotted into the record (see Impl::BindGroupRecord::layout).
  const BindGroupLayoutDescriptor* layout =
      FindRecord(impl_->bindGroupLayouts, descriptor.layout.slotIndex());
  if (layout == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("bind group layout slot {} has no Metal-side descriptor",
                                descriptor.layout.slotIndex())};
  }
  Impl::BindGroupRecord record{descriptor, *layout};
  for (const BindGroupEntry& entry : descriptor.entries) {
    if (const auto* buffer = std::get_if<BufferBinding>(&entry.resource)) {
      // createBindGroup enforces a bijection with the layout, and onCreateBindGroupLayout
      // rejects buffer bindings at or above kMslBufferBindingCount, so this index is in range.
      // kMaxBindings is larger than that, so state the invariant where the write happens.
      UTILS_RELEASE_ASSERT_MSG(entry.binding < shader::kMslBufferBindingCount,
                               "buffer binding is inside the Metal argument table");
      static_assert(kMaxBufferByteSize <= std::numeric_limits<uint32_t>::max(),
                    "buffer lengths are uploaded as uint32; raising the buffer size cap must not "
                    "silently truncate a declared range");
      record.bufferLengths[entry.binding] = static_cast<uint32_t>(buffer->sizeBytes);
    }
  }
  SetSlot(impl_->bindGroups, slotIndex, std::optional<Impl::BindGroupRecord>(std::move(record)));
  return OkStatus();
}

Status MetalDevice::onCreatePipelineLayout(uint32_t slotIndex,
                                           const PipelineLayoutDescriptor& descriptor) {
  // Metal has no pipeline layout object; the descriptor is recorded for completeness. Binding
  // indices map through MslBindingMap.h at draw-encoding time.
  SetSlot(impl_->pipelineLayouts, slotIndex, std::optional<PipelineLayoutDescriptor>(descriptor));
  return OkStatus();
}

Status MetalDevice::onCreateShaderModule(uint32_t slotIndex,
                                         const ShaderModuleDescriptor& descriptor) {
  const ScopedAutoreleasePool autoreleasePool;
  if (descriptor.sourceKind != ShaderSourceKind::Msl) {
    return GpuError{GpuErrorType::Unsupported, "the Metal backend compiles MSL only"};
  }

  if (!descriptor.bufferBindings.has_value()) {
    return GpuError{GpuErrorType::InvalidDescriptor,
                    "the Metal backend requires buffer binding metadata for every MSL module"};
  }

  const NS::SharedPtr<NS::String> source = ToNSString(std::string_view(descriptor.sourceText));
  if (!source) {
    return GpuError{GpuErrorType::InvalidDescriptor,
                    std::format("shader source for '{}' is not valid UTF-8",
                                std::string_view(descriptor.label))};
  }

  const NS::SharedPtr<MTL::CompileOptions> options =
      NS::TransferPtr(MTL::CompileOptions::alloc()->init());
  NS::Error* error = nullptr;
  NS::SharedPtr<MTL::Library> library =
      NS::TransferPtr(impl_->device->newLibrary(source.get(), options.get(), &error));
  if (!library) {
    return GpuError{
        GpuErrorType::InvalidDescriptor,
        std::format("MSL compilation failed for '{}': {}", std::string_view(descriptor.label),
                    DescribeNSError(error, "no compiler diagnostics"))};
  }

  SetSlot(impl_->shaderLibraries, slotIndex, std::move(library));
  return OkStatus();
}

Result<std::array<bool, shader::kMslVertexBufferIndex + 1>>
MetalDevice::Impl::vertexArgumentOccupancy(const RenderPipelineDescriptor& descriptor) const {
  const PipelineLayoutDescriptor* pipelineLayout =
      FindRecord(pipelineLayouts, descriptor.layout.slotIndex());
  if (pipelineLayout == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "render pipeline layout is unavailable"};
  }
  std::array<bool, shader::kMslVertexBufferIndex + 1> occupied{};
  occupied[shader::kMslBufferLengthsIndex] = true;
  for (const BindGroupLayoutRef& groupRef : pipelineLayout->bindGroupLayouts) {
    const BindGroupLayoutDescriptor* group = FindRecord(bindGroupLayouts, groupRef.slotIndex());
    if (group == nullptr) {
      return GpuError{GpuErrorType::InvalidState, "render bind group layout is unavailable"};
    }
    for (const BindGroupLayoutEntry& entry : group->entries) {
      if (HasAllFlags(entry.visibility, ShaderStage::Vertex) &&
          (entry.type == BindingType::UniformBuffer ||
           entry.type == BindingType::ReadOnlyStorageBuffer)) {
        occupied[shader::MslBufferIndex(entry.binding)] = true;
      }
    }
  }
  return occupied;
}

Result<std::vector<uint32_t>> MetalDevice::Impl::vertexBufferIndices(
    const RenderPipelineDescriptor& descriptor) const {
  auto occupancy = vertexArgumentOccupancy(descriptor);
  if (occupancy.hasError()) {
    return std::move(occupancy).error();
  }
  const auto& occupied = occupancy.result();
  std::vector<uint32_t> indices;
  for (uint32_t index = shader::kMslVertexBufferIndex;
       index > 0 && indices.size() < descriptor.vertex.buffers.size(); --index) {
    if (!occupied[index]) {
      indices.push_back(index);
    }
  }
  if (indices.size() != descriptor.vertex.buffers.size()) {
    return GpuError{
        GpuErrorType::Unsupported,
        "vertex buffers and vertex-visible resource buffers exceed Metal argument-table capacity"};
  }
  return indices;
}

/// Translates only the active vertex layouts using their collision-free argument indices.
/// @param vertex Active vertex state. @param indices Metal argument index for each layout.
MTL::VertexDescriptor* CreateVertexDescriptor(const VertexState& vertex,
                                              const std::vector<uint32_t>& indices) {
  if (vertex.buffers.empty()) {
    return nullptr;
  }
  MTL::VertexDescriptor* descriptor = MTL::VertexDescriptor::vertexDescriptor();
  for (size_t slot = 0; slot < vertex.buffers.size(); ++slot) {
    const VertexBufferLayout& layout = vertex.buffers[slot];
    const uint32_t index = indices[slot];
    for (const VertexAttribute& attribute : layout.attributes) {
      MTL::VertexAttributeDescriptor* attributeDescriptor =
          descriptor->attributes()->object(attribute.shaderLocation);
      attributeDescriptor->setFormat(ToMtlVertexFormat(attribute.format));
      attributeDescriptor->setOffset(attribute.offsetBytes);
      attributeDescriptor->setBufferIndex(index);
    }
    MTL::VertexBufferLayoutDescriptor* layoutDescriptor = descriptor->layouts()->object(index);
    layoutDescriptor->setStride(layout.strideBytes);
    layoutDescriptor->setStepFunction(ToMtlStepFunction(layout.stepMode));
  }
  return descriptor;
}

Status MetalDevice::onCreateRenderPipeline(uint32_t slotIndex,
                                           const RenderPipelineDescriptor& descriptor) {
  const ScopedAutoreleasePool autoreleasePool;
  MTL::Library* vertexLibrary =
      GetSlot(impl_->shaderLibraries, descriptor.vertex.module.slotIndex());
  MTL::Library* fragmentLibrary =
      GetSlot(impl_->shaderLibraries, descriptor.fragment.module.slotIndex());
  if (vertexLibrary == nullptr || fragmentLibrary == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    "render pipeline references a shader module with no compiled Metal library"};
  }

  const NS::SharedPtr<NS::String> vertexEntryPoint =
      ToNSString(std::string_view(descriptor.vertex.entryPoint));
  const NS::SharedPtr<NS::String> fragmentEntryPoint =
      ToNSString(std::string_view(descriptor.fragment.entryPoint));
  const NS::SharedPtr<MTL::Function> vertexFunction = NS::TransferPtr(
      vertexEntryPoint ? vertexLibrary->newFunction(vertexEntryPoint.get()) : nullptr);
  const NS::SharedPtr<MTL::Function> fragmentFunction = NS::TransferPtr(
      fragmentEntryPoint ? fragmentLibrary->newFunction(fragmentEntryPoint.get()) : nullptr);
  if (!vertexFunction) {
    return GpuError{GpuErrorType::InvalidDescriptor,
                    std::format("vertex entry point '{}' not found in shader module",
                                std::string_view(descriptor.vertex.entryPoint))};
  }
  if (!fragmentFunction) {
    return GpuError{GpuErrorType::InvalidDescriptor,
                    std::format("fragment entry point '{}' not found in shader module",
                                std::string_view(descriptor.fragment.entryPoint))};
  }

  const NS::SharedPtr<MTL::RenderPipelineDescriptor> pipelineDescriptor =
      NS::TransferPtr(MTL::RenderPipelineDescriptor::alloc()->init());
  pipelineDescriptor->setVertexFunction(vertexFunction.get());
  pipelineDescriptor->setFragmentFunction(fragmentFunction.get());

  auto vertexIndicesResult = impl_->vertexBufferIndices(descriptor);
  if (vertexIndicesResult.hasError()) {
    return std::move(vertexIndicesResult).error();
  }
  std::vector<uint32_t> vertexIndices = std::move(vertexIndicesResult).result();
  pipelineDescriptor->setVertexDescriptor(CreateVertexDescriptor(descriptor.vertex, vertexIndices));

  for (size_t i = 0; i < descriptor.fragment.targets.size(); ++i) {
    const ColorTargetState& target = descriptor.fragment.targets[i];
    MTL::RenderPipelineColorAttachmentDescriptor* attachment =
        pipelineDescriptor->colorAttachments()->object(i);
    attachment->setPixelFormat(ToMtlPixelFormat(target.format));
    attachment->setWriteMask(ToMtlColorWriteMask(target.writeMask));
    if (target.blend.has_value()) {
      attachment->setBlendingEnabled(true);
      attachment->setSourceRGBBlendFactor(ToMtlBlendFactor(target.blend->color.srcFactor));
      attachment->setDestinationRGBBlendFactor(ToMtlBlendFactor(target.blend->color.dstFactor));
      attachment->setRgbBlendOperation(ToMtlBlendOperation(target.blend->color.operation));
      attachment->setSourceAlphaBlendFactor(ToMtlBlendFactor(target.blend->alpha.srcFactor));
      attachment->setDestinationAlphaBlendFactor(ToMtlBlendFactor(target.blend->alpha.dstFactor));
      attachment->setAlphaBlendOperation(ToMtlBlendOperation(target.blend->alpha.operation));
    }
  }

  NS::Error* error = nullptr;
  NS::SharedPtr<MTL::RenderPipelineState> pipelineState =
      NS::TransferPtr(impl_->device->newRenderPipelineState(pipelineDescriptor.get(), &error));
  if (!pipelineState) {
    return GpuError{GpuErrorType::InvalidDescriptor,
                    std::format("Metal render pipeline creation failed for '{}': {}",
                                std::string_view(descriptor.label),
                                DescribeNSError(error, "no pipeline diagnostics"))};
  }

  SetSlot(impl_->renderPipelines, slotIndex,
          std::optional<Impl::RenderPipelineRecord>(Impl::RenderPipelineRecord{
              std::move(pipelineState), descriptor.topology, descriptor.cullMode,
              std::move(vertexIndices),
              !FindRecord(impl_->pipelineLayouts, descriptor.layout.slotIndex())
                   ->bindGroupLayouts.empty()}));
  return OkStatus();
}

Status MetalDevice::onCreateComputePipeline(uint32_t slotIndex,
                                            const ComputePipelineDescriptor& descriptor) {
  const ScopedAutoreleasePool autoreleasePool;
  MTL::Library* library = GetSlot(impl_->shaderLibraries, descriptor.compute.module.slotIndex());
  if (library == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    "compute pipeline references a shader module with no compiled Metal library"};
  }

  const NS::SharedPtr<NS::String> entryPoint =
      ToNSString(std::string_view(descriptor.compute.entryPoint));
  const NS::SharedPtr<MTL::Function> function =
      NS::TransferPtr(entryPoint ? library->newFunction(entryPoint.get()) : nullptr);
  if (!function) {
    return GpuError{GpuErrorType::InvalidDescriptor,
                    std::format("compute entry point '{}' not found in shader module",
                                std::string_view(descriptor.compute.entryPoint))};
  }

  NS::Error* error = nullptr;
  NS::SharedPtr<MTL::ComputePipelineState> pipelineState =
      NS::TransferPtr(impl_->device->newComputePipelineState(function.get(), &error));
  if (!pipelineState) {
    return GpuError{GpuErrorType::InvalidDescriptor,
                    std::format("Metal compute pipeline creation failed for '{}': {}",
                                std::string_view(descriptor.label),
                                DescribeNSError(error, "no pipeline diagnostics"))};
  }
  // The declared threadgroup must fit what the compiled kernel can actually launch; a larger
  // shape would be rejected asynchronously at dispatch instead of here.
  const uint64_t declaredInvocations = uint64_t{descriptor.workgroupSize.x} *
                                       descriptor.workgroupSize.y * descriptor.workgroupSize.z;
  if (declaredInvocations > pipelineState->maxTotalThreadsPerThreadgroup()) {
    return GpuError{
        GpuErrorType::LimitExceeded,
        std::format("compute pipeline '{}' declares {} threads per threadgroup but the compiled "
                    "kernel supports at most {}",
                    std::string_view(descriptor.label), declaredInvocations,
                    pipelineState->maxTotalThreadsPerThreadgroup())};
  }

  SetSlot(impl_->computePipelines, slotIndex,
          std::optional<Impl::ComputePipelineRecord>(
              Impl::ComputePipelineRecord{std::move(pipelineState), descriptor.workgroupSize}));
  return OkStatus();
}

void MetalDevice::onRetireBuffer(uint32_t slotIndex) {
  const ScopedAutoreleasePool autoreleasePool;
  impl_->discardPendingWrites(GetSlot(impl_->buffers, slotIndex), nullptr);
  if (impl_->mappingTable) {
    impl_->mappingTable->invalidateBuffer(slotIndex);
  }
}

void MetalDevice::onRetireTexture(uint32_t slotIndex) {
  const ScopedAutoreleasePool autoreleasePool;
  impl_->discardPendingWrites(nullptr, GetSlot(impl_->textures, slotIndex));
}

void MetalDevice::onDestroyResource(std::string_view resourceName, uint32_t slotIndex) {
  const ScopedAutoreleasePool autoreleasePool;
  // Emptying a slot releases the Metal object it owned. Unknown resource names are ignored; the
  // base class owns their bookkeeping.
  if (resourceName == "buffer") {
    SetSlot(impl_->buffers, slotIndex, NS::SharedPtr<MTL::Buffer>());
  } else if (resourceName == "texture") {
    SetSlot(impl_->textures, slotIndex, NS::SharedPtr<MTL::Texture>());
  } else if (resourceName == "textureView") {
    SetSlot(impl_->textureViewToTexture, slotIndex, std::optional<uint32_t>());
  } else if (resourceName == "sampler") {
    SetSlot(impl_->samplers, slotIndex, NS::SharedPtr<MTL::SamplerState>());
  } else if (resourceName == "bindGroupLayout") {
    SetSlot(impl_->bindGroupLayouts, slotIndex, std::optional<BindGroupLayoutDescriptor>());
  } else if (resourceName == "bindGroup") {
    SetSlot(impl_->bindGroups, slotIndex, std::optional<Impl::BindGroupRecord>());
  } else if (resourceName == "pipelineLayout") {
    SetSlot(impl_->pipelineLayouts, slotIndex, std::optional<PipelineLayoutDescriptor>());
  } else if (resourceName == "shaderModule") {
    SetSlot(impl_->shaderLibraries, slotIndex, NS::SharedPtr<MTL::Library>());
  } else if (resourceName == "renderPipeline") {
    SetSlot(impl_->renderPipelines, slotIndex, std::optional<Impl::RenderPipelineRecord>());
  } else if (resourceName == "computePipeline") {
    SetSlot(impl_->computePipelines, slotIndex, std::optional<Impl::ComputePipelineRecord>());
  }
}

void MetalDevice::Impl::writeIdleBuffer(MTL::Buffer* buffer, uint64_t offsetBytes,
                                        std::span<const uint8_t> bytes) {
  std::memcpy(static_cast<uint8_t*>(buffer->contents()) + offsetBytes, bytes.data(), bytes.size());
  if (needsExplicitHostCoherency()) {
    buffer->didModifyRange(NS::Range::Make(offsetBytes, bytes.size()));
    ++hostWritePublishCount;
  }
}

void MetalDevice::Impl::flushIdleBufferWrites(MTL::Buffer* buffer) {
  for (const PendingWrite& pending : pendingWrites) {
    if (pending.buffer.get() == buffer) {
      writeIdleBuffer(buffer, pending.offsetBytes, pending.bytes);
    }
  }
  discardPendingWrites(buffer, nullptr);
}

Status MetalDevice::onWriteBuffer(uint32_t slotIndex, uint64_t offsetBytes,
                                  std::span<const uint8_t> data) {
  const ScopedAutoreleasePool autoreleasePool;
  MTL::Buffer* buffer = GetSlot(impl_->buffers, slotIndex);
  if (buffer == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("buffer slot {} has no Metal buffer", slotIndex)};
  }

  if (data.empty()) {
    return OkStatus();
  }
  const uint64_t lastUse =
      std::max(bufferLastUseSerial(slotIndex), GetSlot(impl_->bufferUploadSerials, slotIndex));
  if (lastUse > completedSerial() || impl_->hasPendingWrite(buffer, nullptr)) {
    if (offsetBytes % 4 == 0 && data.size() % 4 == 0) {
      auto queued = impl_->queueWrite(Impl::PendingWrite{.slotIndex = slotIndex,
                                                         .buffer = NS::RetainPtr(buffer),
                                                         .offsetBytes = offsetBytes,
                                                         .payloadBytes = data.size()},
                                      data.size());
      if (queued.hasError()) {
        return std::move(queued).error();
      }
      std::memcpy(queued.result()->bytes.data(), data.data(), data.size());
      return OkStatus();
    }
    if (lastUse > completedSerial()) {
      ++impl_->unalignedWriteWaits;
      if (waitForSerialUnlessStalled(lastUse, impl_->unalignedWriteTimeout).end !=
          SerialWaitEnd::Completed) {
        return GpuError{
            GpuErrorType::InvalidState,
            std::format("Metal unaligned buffer write could not complete submission {}", lastUse)};
      }
    }
    impl_->flushIdleBufferWrites(buffer);
  }
  impl_->writeIdleBuffer(buffer, offsetBytes, data);
  return OkStatus();
}

Status MetalDevice::onWriteTexture(uint32_t slotIndex, std::span<const uint8_t> data,
                                   const TexelCopyBufferLayout& dataLayout,
                                   const Extent2d& writeSize, const Origin2d& destinationOrigin) {
  const ScopedAutoreleasePool autoreleasePool;
  MTL::Texture* texture = GetSlot(impl_->textures, slotIndex);
  if (texture == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("texture slot {} has no Metal texture", slotIndex)};
  }

  const uint64_t lastUse =
      std::max(textureLastUseSerial(slotIndex), GetSlot(impl_->textureUploadSerials, slotIndex));
  if (lastUse > completedSerial() || impl_->hasPendingWrite(nullptr, texture)) {
    const MTL::PixelFormat pixelFormat = texture->pixelFormat();
    const uint32_t texelBytes = pixelFormat == MTL::PixelFormatRGBA32Float ? 16
                                : pixelFormat == MTL::PixelFormatR8Unorm   ? 1
                                                                           : 4;
    const uint32_t rowBytes = writeSize.width * texelBytes;
    const uint32_t rowPitch = static_cast<uint32_t>(Impl::StagingSize(rowBytes));
    auto queued =
        impl_->queueWrite(Impl::PendingWrite{.slotIndex = slotIndex,
                                             .texture = NS::RetainPtr(texture),
                                             .size = writeSize,
                                             .origin = destinationOrigin,
                                             .bytesPerRow = rowPitch,
                                             .payloadBytes = uint64_t{rowBytes} * writeSize.height},
                          uint64_t{rowPitch} * writeSize.height);
    if (queued.hasError()) {
      return std::move(queued).error();
    }
    for (uint32_t row = 0; row < writeSize.height; ++row) {
      std::memcpy(queued.result()->bytes.data() + uint64_t{row} * rowPitch,
                  data.data() + dataLayout.offsetBytes + uint64_t{row} * dataLayout.bytesPerRow,
                  rowBytes);
    }
    return OkStatus();
  }

  texture->replaceRegion(MTL::Region::Make2D(destinationOrigin.x, destinationOrigin.y,
                                             writeSize.width, writeSize.height),
                         /*level=*/0, data.data() + dataLayout.offsetBytes, dataLayout.bytesPerRow);
  return OkStatus();
}

Status MetalDevice::Impl::beginEncodedRenderPass(EncodingState& state,
                                                 const BeginRenderPassCommand& beginPass) {
  MTL::RenderPassDescriptor* passDescriptor = MTL::RenderPassDescriptor::renderPassDescriptor();
  const auto& attachments = beginPass.descriptor.colorAttachments;
  for (size_t i = 0; i < attachments.size(); ++i) {
    const RenderPassColorAttachment& attachment = attachments[i];
    const std::optional<uint32_t> textureSlot =
        GetSlot(textureViewToTexture, attachment.view.slotIndex());
    MTL::Texture* texture = textureSlot.has_value() ? GetSlot(textures, *textureSlot) : nullptr;
    if (texture == nullptr) {
      return GpuError{
          GpuErrorType::InvalidState,
          std::format("render pass attachment {} does not resolve to a Metal texture", i)};
    }

    MTL::RenderPassColorAttachmentDescriptor* colorAttachment =
        passDescriptor->colorAttachments()->object(i);
    colorAttachment->setTexture(texture);
    colorAttachment->setLoadAction(ToMtlLoadAction(attachment.loadOp));
    colorAttachment->setStoreAction(ToMtlStoreAction(attachment.storeOp));
    colorAttachment->setClearColor(
        MTL::ClearColor::Make(attachment.clearColor[0], attachment.clearColor[1],
                              attachment.clearColor[2], attachment.clearColor[3]));
  }

  state.lengthTableGroup.reset();
  state.currentRenderPipeline = nullptr;
  state.renderBindGroup.reset();
  state.vertexBindings.fill(std::nullopt);
  state.indexBinding.reset();
  state.renderInputsDirty = true;
  state.renderEncoder = state.commandBuffer->renderCommandEncoder(passDescriptor);
  if (state.renderEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "Metal render command encoder creation failed"};
  }
  return OkStatus();
}

Status MetalDevice::Impl::encodeSetPipeline(EncodingState& state,
                                            const SetPipelineCommand& setPipeline) {
  const RenderPipelineRecord* pipeline =
      FindRecord(renderPipelines, setPipeline.pipelineId.slotIndex);
  if (state.renderEncoder == nullptr || pipeline == nullptr || !pipeline->state) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("setPipeline: pipeline slot {} is not encodable",
                                setPipeline.pipelineId.slotIndex)};
  }
  state.renderEncoder->setRenderPipelineState(pipeline->state.get());
  // Cull mode is encoder state in Metal; apply the pipeline's recorded mode at bind time.
  // Behavioral coverage requires winding-controlled geometry, which the solid-fill test does
  // not exercise: it always uses CullMode::None.
  state.renderEncoder->setCullMode(pipeline->cullMode == CullMode::Back ? MTL::CullModeBack
                                                                        : MTL::CullModeNone);
  state.currentTopology = pipeline->topology;
  state.renderInputsDirty |= state.currentRenderPipeline != pipeline;
  state.currentRenderPipeline = pipeline;
  return OkStatus();
}

Status MetalDevice::Impl::encodeBufferBinding(EncodingState& state, const BindGroupEntry& entry,
                                              const BufferBinding& bufferBinding,
                                              ShaderStage visibility) {
  // Mirror of the MSL emitter's guard: buffer bindings must not reach the reserved
  // stage-in vertex buffer index (or exceed Metal's argument table).
  if (shader::MslBufferIndex(entry.binding) >= shader::kMslVertexBufferIndex) {
    return GpuError{GpuErrorType::Unsupported,
                    std::format("setBindGroup: binding {} maps to Metal buffer index {}, which "
                                "collides with or exceeds the reserved vertex buffer index {}",
                                entry.binding, shader::MslBufferIndex(entry.binding),
                                shader::kMslVertexBufferIndex)};
  }
  MTL::Buffer* buffer = GetSlot(buffers, bufferBinding.buffer.slotIndex());
  if (buffer == nullptr) {
    return GpuError{
        GpuErrorType::InvalidState,
        std::format("setBindGroup: binding {} does not resolve to a Metal buffer", entry.binding)};
  }
  // Required shader metadata makes pipeline creation validate this stage visibility.
  if (state.renderEncoder != nullptr && HasAllFlags(visibility, ShaderStage::Vertex)) {
    state.renderEncoder->setVertexBuffer(buffer, bufferBinding.offsetBytes,
                                         shader::MslBufferIndex(entry.binding));
  }
  if (state.renderEncoder != nullptr && HasAllFlags(visibility, ShaderStage::Fragment)) {
    state.renderEncoder->setFragmentBuffer(buffer, bufferBinding.offsetBytes,
                                           shader::MslBufferIndex(entry.binding));
  }
  if (state.computeEncoder != nullptr && HasAllFlags(visibility, ShaderStage::Compute)) {
    state.computeEncoder->setBuffer(buffer, bufferBinding.offsetBytes,
                                    shader::MslBufferIndex(entry.binding));
  }
  return OkStatus();
}

Status MetalDevice::Impl::encodeTextureBinding(EncodingState& state, const BindGroupEntry& entry,
                                               const TextureViewBinding& viewBinding,
                                               ShaderStage visibility) {
  const std::optional<uint32_t> textureSlot =
      GetSlot(textureViewToTexture, viewBinding.view.slotIndex());
  MTL::Texture* texture = textureSlot.has_value() ? GetSlot(textures, *textureSlot) : nullptr;
  if (texture == nullptr) {
    return GpuError{
        GpuErrorType::InvalidState,
        std::format("setBindGroup: binding {} does not resolve to a Metal texture", entry.binding)};
  }
  if (state.renderEncoder != nullptr && HasAllFlags(visibility, ShaderStage::Vertex)) {
    state.renderEncoder->setVertexTexture(texture, shader::MslTextureIndex(entry.binding));
  }
  if (state.renderEncoder != nullptr && HasAllFlags(visibility, ShaderStage::Fragment)) {
    state.renderEncoder->setFragmentTexture(texture, shader::MslTextureIndex(entry.binding));
  }
  if (state.computeEncoder != nullptr && HasAllFlags(visibility, ShaderStage::Compute)) {
    state.computeEncoder->setTexture(texture, shader::MslTextureIndex(entry.binding));
  }
  return OkStatus();
}

Status MetalDevice::Impl::encodeSamplerBinding(EncodingState& state, const BindGroupEntry& entry,
                                               const SamplerBinding& samplerBinding,
                                               ShaderStage visibility) {
  MTL::SamplerState* sampler = GetSlot(samplers, samplerBinding.sampler.slotIndex());
  if (sampler == nullptr) {
    return GpuError{
        GpuErrorType::InvalidState,
        std::format("setBindGroup: binding {} does not resolve to a Metal sampler", entry.binding)};
  }
  if (state.renderEncoder != nullptr && HasAllFlags(visibility, ShaderStage::Vertex)) {
    state.renderEncoder->setVertexSamplerState(sampler, shader::MslSamplerIndex(entry.binding));
  }
  if (state.renderEncoder != nullptr && HasAllFlags(visibility, ShaderStage::Fragment)) {
    state.renderEncoder->setFragmentSamplerState(sampler, shader::MslSamplerIndex(entry.binding));
  }
  if (state.computeEncoder != nullptr && HasAllFlags(visibility, ShaderStage::Compute)) {
    state.computeEncoder->setSamplerState(sampler, shader::MslSamplerIndex(entry.binding));
  }
  return OkStatus();
}

Status MetalDevice::Impl::encodeBindGroupEntry(EncodingState& state,
                                               const BindGroupLayoutDescriptor& layout,
                                               const BindGroupEntry& entry) {
  ShaderStage visibility = ShaderStage::None;
  for (const BindGroupLayoutEntry& layoutEntry : layout.entries) {
    if (layoutEntry.binding == entry.binding) {
      visibility = layoutEntry.visibility;
      break;
    }
  }

  if (const auto* bufferBinding = std::get_if<BufferBinding>(&entry.resource)) {
    return encodeBufferBinding(state, entry, *bufferBinding, visibility);
  } else if (const auto* viewBinding = std::get_if<TextureViewBinding>(&entry.resource)) {
    return encodeTextureBinding(state, entry, *viewBinding, visibility);
  } else if (const auto* samplerBinding = std::get_if<SamplerBinding>(&entry.resource)) {
    return encodeSamplerBinding(state, entry, *samplerBinding, visibility);
  }
  return OkStatus();
}

void MetalDevice::Impl::encodeBufferLengths(EncodingState& state, const BindGroupRecord& group,
                                            const ResourceIdentity& groupId) {
  if (state.lengthTableGroup == groupId) {
    return;
  }
  state.lengthTableGroup = groupId;
  const uint32_t* lengths = group.bufferLengths.data();
  constexpr size_t kLengthBytes = sizeof(group.bufferLengths);
  // The emitter passes this table to every entry point of a module containing runtime arrays,
  // including entry points that do not statically use an array themselves.
  if (state.renderEncoder != nullptr) {
    state.renderEncoder->setVertexBytes(lengths, kLengthBytes, shader::kMslBufferLengthsIndex);
    state.renderEncoder->setFragmentBytes(lengths, kLengthBytes, shader::kMslBufferLengthsIndex);
  }
  if (state.computeEncoder != nullptr) {
    state.computeEncoder->setBytes(lengths, kLengthBytes, shader::kMslBufferLengthsIndex);
  }
}

Status MetalDevice::Impl::encodeSetBindGroup(EncodingState& state,
                                             const SetBindGroupCommand& setBindGroup) {
  if (setBindGroup.index != 0) {
    return GpuError{GpuErrorType::Unsupported,
                    "the Metal backend maps bind group 0 only (MslBindingMap.h)"};
  }
  const BindGroupRecord* bindGroup = FindRecord(bindGroups, setBindGroup.bindGroupId.slotIndex);
  if ((state.renderEncoder == nullptr && state.computeEncoder == nullptr) || bindGroup == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("setBindGroup: bind group slot {} is not encodable",
                                setBindGroup.bindGroupId.slotIndex)};
  }

  if (state.renderEncoder != nullptr) {
    state.renderInputsDirty |= state.renderBindGroup != setBindGroup.bindGroupId;
    state.renderBindGroup = setBindGroup.bindGroupId;
    return OkStatus();
  }
  for (const BindGroupEntry& entry : bindGroup->descriptor.entries) {
    Status bindStatus = encodeBindGroupEntry(state, bindGroup->layout, entry);
    if (bindStatus.hasError()) {
      return bindStatus;
    }
  }
  encodeBufferLengths(state, *bindGroup, setBindGroup.bindGroupId);
  return OkStatus();
}

Status MetalDevice::Impl::encodeSetVertexBuffer(EncodingState& state,
                                                const SetVertexBufferCommand& setVertexBuffer) {
  MTL::Buffer* buffer = GetSlot(buffers, setVertexBuffer.bufferId.slotIndex);
  if (state.renderEncoder == nullptr || buffer == nullptr ||
      setVertexBuffer.slot >= state.vertexBindings.size()) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("setVertexBuffer: buffer slot {} is not encodable",
                                setVertexBuffer.bufferId.slotIndex)};
  }
  const auto& prior = state.vertexBindings[setVertexBuffer.slot];
  const bool changed = !prior || prior->bufferId != setVertexBuffer.bufferId ||
                       prior->offsetBytes != setVertexBuffer.offsetBytes;
  state.vertexBindings[setVertexBuffer.slot] = setVertexBuffer;
  if (changed && state.currentRenderPipeline != nullptr &&
      setVertexBuffer.slot < state.currentRenderPipeline->vertexBufferIndices.size()) {
    state.renderInputsDirty = true;
  }
  return OkStatus();
}

Status MetalDevice::Impl::encodeSetIndexBuffer(EncodingState& state,
                                               const SetIndexBufferCommand& setIndexBuffer) {
  MTL::Buffer* buffer = GetSlot(buffers, setIndexBuffer.bufferId.slotIndex);
  if (state.renderEncoder == nullptr || buffer == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("setIndexBuffer: buffer slot {} is not encodable",
                                setIndexBuffer.bufferId.slotIndex)};
  }
  state.indexBinding = setIndexBuffer;
  return OkStatus();
}

Status MetalDevice::Impl::bindRenderInputs(EncodingState& state) {
  if (!state.renderInputsDirty) {
    return OkStatus();
  }
  const RenderPipelineRecord* pipeline = state.currentRenderPipeline;
  if (pipeline == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "draw without an active render pipeline"};
  }
  if (pipeline->usesBindGroup) {
    const BindGroupRecord* group =
        state.renderBindGroup ? FindRecord(bindGroups, state.renderBindGroup->slotIndex) : nullptr;
    if (group == nullptr) {
      return GpuError{GpuErrorType::InvalidState, "draw without a bound resource group"};
    }
    for (const BindGroupEntry& entry : group->descriptor.entries) {
      Status status = encodeBindGroupEntry(state, group->layout, entry);
      if (status.hasError()) {
        return status;
      }
    }
    encodeBufferLengths(state, *group, *state.renderBindGroup);
  }
  for (size_t slot = 0; slot < pipeline->vertexBufferIndices.size(); ++slot) {
    const auto& binding = state.vertexBindings[slot];
    MTL::Buffer* buffer = binding ? GetSlot(buffers, binding->bufferId.slotIndex) : nullptr;
    if (buffer == nullptr) {
      return GpuError{GpuErrorType::InvalidState, "draw without a bound vertex buffer"};
    }
    state.renderEncoder->setVertexBuffer(buffer, binding->offsetBytes,
                                         pipeline->vertexBufferIndices[slot]);
  }
  state.renderInputsDirty = false;
  return OkStatus();
}

Status MetalDevice::Impl::encodeSetScissorRect(EncodingState& state,
                                               const SetScissorRectCommand& setScissor) {
  if (state.renderEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "setScissorRect outside a render pass"};
  }
  state.renderEncoder->setScissorRect(
      MTL::ScissorRect{setScissor.x, setScissor.y, setScissor.width, setScissor.height});
  return OkStatus();
}

Status MetalDevice::Impl::encodeSetViewport(EncodingState& state,
                                            const SetViewportCommand& setViewport) {
  if (state.renderEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "setViewport outside a render pass"};
  }
  state.renderEncoder->setViewport(MTL::Viewport{setViewport.x, setViewport.y, setViewport.width,
                                                 setViewport.height, setViewport.minDepth,
                                                 setViewport.maxDepth});
  return OkStatus();
}

Status MetalDevice::Impl::encodeDraw(EncodingState& state, const DrawCommand& draw) {
  if (state.renderEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "draw outside a render pass"};
  }
  if (Status status = bindRenderInputs(state); status.hasError()) {
    return status;
  }
  state.renderEncoder->drawPrimitives(ToMtlPrimitiveType(state.currentTopology), draw.firstVertex,
                                      draw.vertexCount, draw.instanceCount, draw.firstInstance);
  return OkStatus();
}

Status MetalDevice::Impl::encodeDrawIndexed(EncodingState& state, const DrawIndexedCommand& draw) {
  if (state.renderEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "drawIndexed outside a render pass"};
  }
  MTL::Buffer* indexBuffer =
      state.indexBinding ? GetSlot(buffers, state.indexBinding->bufferId.slotIndex) : nullptr;
  if (indexBuffer == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "drawIndexed without a bound index buffer"};
  }
  if (Status status = bindRenderInputs(state); status.hasError()) {
    return status;
  }
  if (IsEmptyIndexedDraw(draw)) {
    return OkStatus();
  }
  const uint64_t indexBytes = IndexFormatByteSize(state.indexBinding->format);
  // The encoder bounded (firstIndex + indexCount) * indexBytes to the bound range in 64 bits.
  const uint64_t indexBufferOffset =
      state.indexBinding->offsetBytes + uint64_t{draw.firstIndex} * indexBytes;
  state.renderEncoder->drawIndexedPrimitives(
      ToMtlPrimitiveType(state.currentTopology), draw.indexCount,
      state.indexBinding->format == IndexFormat::Uint16 ? MTL::IndexTypeUInt16
                                                        : MTL::IndexTypeUInt32,
      indexBuffer, indexBufferOffset, draw.instanceCount, draw.baseVertex, draw.firstInstance);
  return OkStatus();
}

Status MetalDevice::Impl::encodeEndRenderPass(EncodingState& state) {
  if (state.renderEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "endRenderPass without an active render pass"};
  }
  state.renderEncoder->endEncoding();
  state.renderEncoder = nullptr;
  return OkStatus();
}

Status MetalDevice::Impl::encodeCopyTextureToBuffer(EncodingState& state,
                                                    const CopyTextureToBufferCommand& copy) {
  if (state.renderEncoder != nullptr) {
    return GpuError{GpuErrorType::InvalidState, "copyTextureToBuffer inside a render pass"};
  }
  MTL::Texture* texture = GetSlot(textures, copy.textureId.slotIndex);
  MTL::Buffer* buffer = GetSlot(buffers, copy.bufferId.slotIndex);
  if (texture == nullptr || buffer == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    "copyTextureToBuffer: source texture or destination buffer is missing"};
  }
  MTL::BlitCommandEncoder* blitEncoder = state.commandBuffer->blitCommandEncoder();
  if (blitEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "Metal blit command encoder creation failed"};
  }
  blitEncoder->copyFromTexture(
      texture, /*sourceSlice=*/0, /*sourceLevel=*/0, MTL::Origin::Make(0, 0, 0),
      MTL::Size::Make(copy.copySize.width, copy.copySize.height, 1), buffer,
      copy.layout.offsetBytes, copy.layout.bytesPerRow,
      static_cast<uint64_t>(copy.layout.bytesPerRow) * copy.layout.rowsPerImage);
  requireHostSync(state, buffer);
  blitEncoder->endEncoding();
  return OkStatus();
}

Status MetalDevice::Impl::encodeCopyTextureToTexture(EncodingState& state,
                                                     const CopyTextureToTextureCommand& copy) {
  if (state.renderEncoder != nullptr) {
    return GpuError{GpuErrorType::InvalidState, "copyTextureToTexture inside a render pass"};
  }
  if (state.computeEncoder != nullptr) {
    return GpuError{GpuErrorType::InvalidState, "copyTextureToTexture inside a compute pass"};
  }
  MTL::Texture* source = GetSlot(textures, copy.textureSrcId.slotIndex);
  MTL::Texture* destination = GetSlot(textures, copy.textureDstId.slotIndex);
  if (source == nullptr || destination == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    "copyTextureToTexture: source or destination texture is missing"};
  }
  MTL::BlitCommandEncoder* blitEncoder = state.commandBuffer->blitCommandEncoder();
  if (blitEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "Metal blit command encoder creation failed"};
  }
  blitEncoder->copyFromTexture(
      source, /*sourceSlice=*/0, /*sourceLevel=*/0,
      MTL::Origin::Make(copy.sourceOrigin.x, copy.sourceOrigin.y, 0),
      MTL::Size::Make(copy.copySize.width, copy.copySize.height, 1), destination,
      /*destinationSlice=*/0, /*destinationLevel=*/0,
      MTL::Origin::Make(copy.destinationOrigin.x, copy.destinationOrigin.y, 0));
  blitEncoder->endEncoding();
  return OkStatus();
}

std::optional<Status> MetalDevice::Impl::encodeRenderCommand(EncodingState& state,
                                                             const Command& command) {
  if (const auto* beginPass = std::get_if<BeginRenderPassCommand>(&command)) {
    return beginEncodedRenderPass(state, *beginPass);
  } else if (const auto* setPipeline = std::get_if<SetPipelineCommand>(&command)) {
    return encodeSetPipeline(state, *setPipeline);
  } else if (const auto* setBindGroup = std::get_if<SetBindGroupCommand>(&command)) {
    return encodeSetBindGroup(state, *setBindGroup);
  } else if (const auto* setVertexBuffer = std::get_if<SetVertexBufferCommand>(&command)) {
    return encodeSetVertexBuffer(state, *setVertexBuffer);
  } else if (const auto* setIndexBuffer = std::get_if<SetIndexBufferCommand>(&command)) {
    return encodeSetIndexBuffer(state, *setIndexBuffer);
  } else if (const auto* setScissor = std::get_if<SetScissorRectCommand>(&command)) {
    return encodeSetScissorRect(state, *setScissor);
  } else if (const auto* setViewport = std::get_if<SetViewportCommand>(&command)) {
    return encodeSetViewport(state, *setViewport);
  } else if (const auto* draw = std::get_if<DrawCommand>(&command)) {
    return encodeDraw(state, *draw);
  } else if (const auto* drawIndexed = std::get_if<DrawIndexedCommand>(&command)) {
    return encodeDrawIndexed(state, *drawIndexed);
  } else if (std::get_if<EndRenderPassCommand>(&command) != nullptr) {
    return encodeEndRenderPass(state);
  }
  return std::nullopt;
}

Status MetalDevice::Impl::beginEncodedComputePass(EncodingState& state) {
  state.lengthTableGroup.reset();
  state.computeEncoder = state.commandBuffer->computeCommandEncoder();
  if (state.computeEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "Metal compute command encoder creation failed"};
  }
  return OkStatus();
}

Status MetalDevice::Impl::encodeSetComputePipeline(EncodingState& state,
                                                   const SetComputePipelineCommand& setPipeline) {
  const ComputePipelineRecord* pipeline =
      FindRecord(computePipelines, setPipeline.pipelineId.slotIndex);
  if (state.computeEncoder == nullptr || pipeline == nullptr || !pipeline->state) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("setPipeline: compute pipeline slot {} is not encodable",
                                setPipeline.pipelineId.slotIndex)};
  }
  state.computeEncoder->setComputePipelineState(pipeline->state.get());
  state.currentWorkgroupSize = pipeline->workgroupSize;
  return OkStatus();
}

Status MetalDevice::Impl::encodeDispatchWorkgroups(EncodingState& state,
                                                   const DispatchWorkgroupsCommand& dispatch) {
  if (state.computeEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "dispatchWorkgroups outside a compute pass"};
  }
  const MTL::Size threadgroups =
      MTL::Size::Make(dispatch.workgroupCountX, dispatch.workgroupCountY, dispatch.workgroupCountZ);
  const MTL::Size threadsPerThreadgroup = MTL::Size::Make(
      state.currentWorkgroupSize.x, state.currentWorkgroupSize.y, state.currentWorkgroupSize.z);
  state.computeEncoder->dispatchThreadgroups(threadgroups, threadsPerThreadgroup);
  return OkStatus();
}

Status MetalDevice::Impl::encodeEndComputePass(EncodingState& state) {
  if (state.computeEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "endComputePass without an active compute pass"};
  }
  state.computeEncoder->endEncoding();
  state.computeEncoder = nullptr;
  return OkStatus();
}

std::optional<Status> MetalDevice::Impl::encodeComputeCommand(EncodingState& state,
                                                              const Command& command) {
  if (std::get_if<BeginComputePassCommand>(&command) != nullptr) {
    return beginEncodedComputePass(state);
  } else if (const auto* setPipeline = std::get_if<SetComputePipelineCommand>(&command)) {
    return encodeSetComputePipeline(state, *setPipeline);
  } else if (const auto* dispatch = std::get_if<DispatchWorkgroupsCommand>(&command)) {
    return encodeDispatchWorkgroups(state, *dispatch);
  } else if (std::get_if<EndComputePassCommand>(&command) != nullptr) {
    return encodeEndComputePass(state);
  }
  return std::nullopt;
}

std::optional<Status> MetalDevice::Impl::encodeCopyCommand(EncodingState& state,
                                                           const Command& command) {
  if (const auto* copy = std::get_if<CopyTextureToBufferCommand>(&command)) {
    return encodeCopyTextureToBuffer(state, *copy);
  } else if (const auto* textureCopy = std::get_if<CopyTextureToTextureCommand>(&command)) {
    return encodeCopyTextureToTexture(state, *textureCopy);
  }
  return std::nullopt;
}

Status MetalDevice::Impl::encodeCommand(EncodingState& state, const Command& command) {
  if (std::optional<Status> status = encodeRenderCommand(state, command)) {
    return *status;
  }
  if (std::optional<Status> status = encodeComputeCommand(state, command)) {
    return *status;
  }
  if (std::optional<Status> status = encodeCopyCommand(state, command)) {
    return *status;
  }
  return OkStatus();
}

void MetalDevice::Impl::attachCompletionHandler(std::span<EncodingState> states,
                                                uint64_t submissionSerial) {
  std::shared_ptr<CompletionState> sharedState = completionState;
  const uint64_t uploadBytes = pendingStagingBytes;
  const uint64_t payloadBytes = pendingPayloadBytes;
  sharedState->inFlightStagingBytes.fetch_add(uploadBytes, std::memory_order_relaxed);
  sharedState->inFlightPayloadBytes.fetch_add(payloadBytes, std::memory_order_relaxed);

  const size_t lastIndex = states.size() - 1;
  std::optional<size_t> injectedFailureIndex;
  if (std::exchange(failNextSubmission, false)) {
    injectedFailureIndex = std::min(failedCommandBufferIndex.value_or(lastIndex), lastIndex);
  }
  const bool held = std::exchange(holdNextCompletion, false);
  if (held) {
    std::lock_guard<std::mutex> lock(sharedState->mutex);
    sharedState->heldSerial = submissionSerial;
  }

  // Every buffer of the submission reports its own outcome, and the submission completes when the
  // last of them has, whatever order their handlers run in: a frame is several buffers, and a
  // failure in any one of them is the submission's failure.
  auto outcome = std::make_shared<SubmissionOutcome>(states.size());
  // The handoff token. A plain pointer is copied into each handler without an instrumented copy
  // helper, so the handler can read it before the acquire and then read the rest of what it
  // captured.
  const SubmissionOutcome* const handoff = outcome.get();
  for (size_t index = 0; index < states.size(); ++index) {
    states[index].commandBuffer->addCompletedHandler(^(MTL::CommandBuffer* completedBuffer) {
      ReceiveCompletionHandoff(handoff);
      // Metal's completion queue need not drain a pool per handler, so this one drains its own.
      const ScopedAutoreleasePool autoreleasePool;
      const NS::Error* bufferError = completedBuffer->error();
      if (bufferError == nullptr && injectedFailureIndex == index) {
        bufferError = InjectedCommandBufferFailure();
      }
      FinishCommandBuffer(*sharedState, *outcome, bufferError, submissionSerial, index, held,
                          uploadBytes, payloadBytes);
    });
  }
  // Every handler is attached and none can run before its buffer is committed, which the caller
  // does next.
  PublishCompletionHandoff(handoff);
}

void MetalDevice::Impl::requireHostSync(EncodingState& state, MTL::Buffer* buffer) {
  if (needsExplicitHostCoherency() &&
      std::ranges::find(state.hostReadBuffers, buffer) == state.hostReadBuffers.end()) {
    state.hostReadBuffers.push_back(buffer);
  }
}

Status MetalDevice::Impl::encodeHostCoherencySync(EncodingState& state) {
  if (state.hostReadBuffers.empty()) {
    return OkStatus();
  }
  MTL::BlitCommandEncoder* blitEncoder = state.commandBuffer->blitCommandEncoder();
  if (blitEncoder == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    "Metal blit command encoder creation failed for the host-coherency sync"};
  }
  for (MTL::Buffer* buffer : state.hostReadBuffers) {
    blitEncoder->synchronizeResource(buffer);
  }
  blitEncoder->endEncoding();
  ++deviceWritePublishCount;
  return OkStatus();
}

Status MetalDevice::Impl::encodePendingWrites(EncodingState& state) {
  if (pendingWrites.empty()) {
    return OkStatus();
  }
  const MTL::ResourceOptions options =
      unifiedMemory ? MTL::ResourceStorageModeShared : MTL::ResourceStorageModeManaged;
  const NS::SharedPtr<MTL::Buffer> staging =
      NS::TransferPtr(device->newBuffer(pendingStagingBytes, options));
  ++stagingAllocations;
  if (!staging) {
    return GpuError{GpuErrorType::InvalidState, "Metal queue-write staging allocation failed"};
  }
  uint64_t sourceOffset = 0;
  for (const PendingWrite& write : pendingWrites) {
    std::memcpy(static_cast<uint8_t*>(staging->contents()) + sourceOffset, write.bytes.data(),
                write.bytes.size());
    sourceOffset += StagingSize(write.bytes.size());
  }
  if (needsExplicitHostCoherency()) {
    staging->didModifyRange(NS::Range::Make(0, pendingStagingBytes));
    ++hostWritePublishCount;
  }
  MTL::BlitCommandEncoder* blit = state.commandBuffer->blitCommandEncoder();
  if (blit == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "Metal queue-write blit encoder creation failed"};
  }
  sourceOffset = 0;
  for (const PendingWrite& write : pendingWrites) {
    if (write.buffer) {
      blit->copyFromBuffer(staging.get(), sourceOffset, write.buffer.get(), write.offsetBytes,
                           write.bytes.size());
      requireHostSync(state, write.buffer.get());
    } else {
      blit->copyFromBuffer(staging.get(), sourceOffset, write.bytesPerRow,
                           /*sourceBytesPerImage=*/0,
                           MTL::Size::Make(write.size.width, write.size.height, 1),
                           write.texture.get(), /*destinationSlice=*/0, /*destinationLevel=*/0,
                           MTL::Origin::Make(write.origin.x, write.origin.y, 0));
    }
    sourceOffset += StagingSize(write.bytes.size());
  }
  blit->endEncoding();
  return OkStatus();
}

Status MetalDevice::Impl::beginSubmission(EncodingState& state, bool encodeQueuedWrites) {
  if (!commandQueue) {
    // MTL::CommandQueue::commandBuffer blocks without a bound once the queue's uncompleted
    // buffers reach its maximum, so the queue is sized never to fill. waitForCommandBufferRoom
    // admits a submission only when its buffers, counted before any of them is acquired, keep
    // the buffers committed and not yet completed within kMaxCommandBuffersInFlight. Metal can
    // count a buffer as uncompleted for a moment after its completion handler has run, so the
    // queue holds one more submission's worth as a margin for buffers it is still retiring.
    commandQueue = NS::TransferPtr(device->newCommandQueue(
        kMaxCommandBuffersInFlight + Device::kMaxCommandBuffersPerSubmission));
    if (!commandQueue) {
      return GpuError{GpuErrorType::InvalidState, "Metal command queue creation failed"};
    }
  }

  state.commandBuffer = commandQueue->commandBuffer();
  if (state.commandBuffer == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "Metal command buffer creation failed"};
  }

  if (submissionGate) {
    state.commandBuffer->encodeWait(submissionGate.get(), ++submissionGateTickets);
  }
  // The submission's first buffer carries the waits; the rest run after it on this queue.
  if (encodeQueuedWrites) {
    for (const PendingSourceWait& wait : pendingSourceWaits) {
      state.commandBuffer->encodeWait(wait.producer->completionEvent.get(), wait.serial);
    }
  }

  return encodeQueuedWrites ? encodePendingWrites(state) : OkStatus();
}

Status MetalDevice::Impl::waitForCommandBufferRoom(const MetalDevice& device,
                                                   uint64_t submissionSerial, uint64_t buffers) {
  CompletionState& state = *completionState;
  {
    std::lock_guard<std::mutex> lock(state.watermarkMutex);
    if (state.buffersOutstanding + buffers <= kMaxCommandBuffersInFlight) {
      return OkStatus();
    }
  }
  commandBufferRoomWaits.fetch_add(1, std::memory_order_release);
  pruneOutstandingSources();

  using Clock = std::chrono::steady_clock;
  const auto stallBound = std::chrono::duration_cast<Clock::duration>(
      std::chrono::duration<double>(submissionStallTimeoutSeconds));
  const auto cap = std::chrono::duration_cast<Clock::duration>(
      std::chrono::duration<double>(submissionWaitCapSeconds));
  const Clock::time_point waitStart = state.now();
  ProgressWaitEnd end = ProgressWaitEnd::Failed;
  {
    std::unique_lock<std::mutex> lock(state.watermarkMutex);
    end = waitWhileProgressing(
        lock,
        [&]() -> std::optional<bool> {
          // The loss first: a root lost during the wait takes no more work, even work it now has
          // room for.
          if (device.isLost()) {
            return false;
          }
          if (state.buffersOutstanding + buffers <= kMaxCommandBuffersInFlight) {
            return true;
          }
          return std::nullopt;
        },
        stallBound, cap, waitStart);
  }
  if (end == ProgressWaitEnd::Met) {
    return OkStatus();
  }
  if (end == ProgressWaitEnd::Failed) {
    return GpuError{GpuErrorType::DeviceLost,
                    "submit: the Metal root was lost while the submission waited for room"};
  }
  const bool capped = end == ProgressWaitEnd::Capped;
  // Declared with the lock released: the declaration runs this device's loss release, which takes
  // it.
  device.markLostAfterWaitTimeout(
      DeviceLostWaitSite::QueueIdle,
      std::chrono::duration_cast<std::chrono::milliseconds>(state.now() - waitStart),
      capped ? "a Metal submission waited for room in flight longer than its cap"
             : "no Metal command buffer in flight, nor work it waits on, completed within the "
               "stall bound");
  return GpuError{
      GpuErrorType::DeviceLost,
      capped ? std::format("submit: submission {} waited {} s for room among the command buffers "
                           "in flight, so it was refused and the Metal root declared lost",
                           submissionSerial, submissionWaitCapSeconds)
             : std::format("submit: no work in flight completed within {} s, so submission {} was "
                           "refused and the Metal root declared lost",
                           submissionStallTimeoutSeconds, submissionSerial)};
}

std::chrono::steady_clock::time_point MetalDevice::Impl::latestProgressLocked() {
  std::chrono::steady_clock::time_point latest = completionState->lastProgress();
  const uint64_t completed = completionState->completedSerial.load(std::memory_order_acquire);
  for (OutstandingSources& sources : outstandingSources) {
    if (sources.serial <= completed) {
      continue;
    }
    for (AwaitedProducer& awaited : sources.producers) {
      if (!awaited.metAt.has_value()) {
        const std::shared_ptr<CompletionState> producer = awaited.producer.lock();
        if (producer == nullptr) {
          continue;
        }
        if (producer->completedSerial.load(std::memory_order_acquire) < awaited.serial) {
          latest = std::max(latest, producer->lastProgress());
          continue;
        }
        // Met since the last look. The producer's last progress is no earlier than the completion
        // that met the wait, and no later than this look.
        awaited.metAt = producer->lastProgress();
      }
      latest = std::max(latest, *awaited.metAt);
    }
  }
  return latest;
}

void MetalDevice::Impl::pruneOutstandingSources() {
  const uint64_t completed = completionState->completedSerial.load(std::memory_order_acquire);
  while (!outstandingSources.empty() && outstandingSources.front().serial <= completed) {
    outstandingSources.pop_front();
  }
}

void MetalDevice::Impl::didSubmitWrites(uint64_t submissionSerial) {
  if (!pendingWrites.empty()) {
    // Upload destinations need ordering even when the caller's command stream never names them.
    for (const PendingWrite& write : pendingWrites) {
      SetSlot(write.buffer ? bufferUploadSerials : textureUploadSerials, write.slotIndex,
              submissionSerial);
    }
    ++submittedUploadBatches;
    pendingWrites.clear();
    pendingStagingBytes = 0;
    pendingPayloadBytes = 0;
  }
}

Status MetalDevice::Impl::encodeSubmittedCommandBuffer(EncodingState& state,
                                                       std::span<const Command> commands,
                                                       bool encodeQueuedWrites) {
  if (Status status = beginSubmission(state, encodeQueuedWrites); status.hasError()) {
    return status;
  }

  // On any encoding failure, close an open encoder before returning so the un-committed command
  // buffer tears down cleanly, then fail closed.
  const auto failEncoding = [&state](Status error) -> Status {
    if (state.renderEncoder != nullptr) {
      state.renderEncoder->endEncoding();
      state.renderEncoder = nullptr;
    }
    if (state.computeEncoder != nullptr) {
      state.computeEncoder->endEncoding();
      state.computeEncoder = nullptr;
    }
    return error;
  };

  for (const Command& command : commands) {
    Status encodeStatus = encodeCommand(state, command);
    if (encodeStatus.hasError()) {
      return failEncoding(std::move(encodeStatus));
    }
  }

  if (state.renderEncoder != nullptr || state.computeEncoder != nullptr) {
    // The encoder state machine guarantees passes are ended before finish; fail closed anyway.
    return failEncoding(
        GpuError{GpuErrorType::InvalidState, "submitted command stream left a pass open"});
  }

  // Queued buffer uploads and readback copies are the only GPU buffer writers.
  if (Status status = encodeHostCoherencySync(state); status.hasError()) {
    return failEncoding(std::move(status));
  }
  return OkStatus();
}

Status MetalDevice::onSubmit(uint64_t submissionSerial,
                             std::span<const SubmittedCommandBuffer> commandBuffers) {
  const ScopedAutoreleasePool autoreleasePool;
  if (isLost()) {
    return GpuError{GpuErrorType::DeviceLost, "submit: the Metal root is lost"};
  }
  // One native command buffer per submitted buffer, committed in order on the one queue this
  // device owns, rather than one native buffer carrying the whole submission: command buffers
  // committed to a queue execute in commit order, and a single very large command buffer stalls
  // the completion path, so the caller's split is kept rather than flattened. Nothing is
  // committed until every buffer has encoded, so an encoding failure partway through leaves the
  // queue exactly as it was.
  if (commandBuffers.empty()) {
    // The runtime refuses an empty submission before it reaches a backend; fail closed anyway,
    // because the completion handler below has to go on a command buffer that exists.
    return GpuError{GpuErrorType::InvalidState, "submission carried no command buffer"};
  }
  // Before any native buffer is acquired, so the queue never blocks, and before anything is
  // encoded, so a refusal leaves the queue and the queued uploads as they were.
  if (Status room = impl_->waitForCommandBufferRoom(*this, submissionSerial, commandBuffers.size());
      room.hasError()) {
    return room;
  }

  std::vector<Impl::EncodingState> states(commandBuffers.size());
  for (size_t i = 0; i < commandBuffers.size(); ++i) {
    // Only the first buffer carries the queued uploads: they are one batch for the submission,
    // and repeating them would copy each payload once per buffer.
    if (Status status =
            impl_->encodeSubmittedCommandBuffer(states[i], commandBuffers[i].commands, i == 0);
        status.hasError()) {
      return status;
    }
  }

  // One serial gets one completion, published once every buffer of the submission has reported.
  impl_->attachCompletionHandler(states, submissionSerial);
  if (std::function<void()> hook = std::exchange(impl_->beforeQueueSubmitHookForTest, nullptr)) {
    hook();
  }
  // Counted before the first commit, so no handler can count a buffer out before it is in.
  impl_->completionState->noteCommitted(states.size());
  for (Impl::EncodingState& state : states) {
    state.commandBuffer->commit();
  }
  impl_->completionState->committedSerial.store(submissionSerial, std::memory_order_release);
  impl_->didSubmitWrites(submissionSerial);
  impl_->pruneOutstandingSources();
  if (!impl_->pendingSourceWaits.empty()) {
    Impl::OutstandingSources sources{submissionSerial, {}};
    sources.producers.reserve(impl_->pendingSourceWaits.size());
    for (const Impl::PendingSourceWait& wait : impl_->pendingSourceWaits) {
      sources.producers.push_back(Impl::AwaitedProducer{wait.producer, wait.serial});
    }
    impl_->outstandingSources.push_back(std::move(sources));
  }

  return OkStatus();
}

Status MetalDevice::onSubmitAfterSources(uint64_t submissionSerial,
                                         std::span<const SubmittedCommandBuffer> commandBuffers,
                                         std::span<const SourceWait> waits) {
  impl_->pendingSourceWaits.clear();
  for (const SourceWait& wait : waits) {
    const std::shared_ptr<CompletionState>& producer =
        static_cast<const MetalExportedTexture&>(*wait.backing).producer();
    const auto sameProducer = [&producer](const Impl::PendingSourceWait& pending) {
      return pending.producer == producer;
    };
    if (auto pending = std::ranges::find_if(impl_->pendingSourceWaits, sameProducer);
        pending != impl_->pendingSourceWaits.end()) {
      pending->serial = std::max(pending->serial, wait.serial);
    } else {
      impl_->pendingSourceWaits.push_back(Impl::PendingSourceWait{producer, wait.serial});
    }
  }
  Status status = onSubmit(submissionSerial, commandBuffers);
  impl_->pendingSourceWaits.clear();
  return status;
}

void MetalDevice::Impl::releaseFrameTextureSlot(uint32_t slotIndex,
                                                const MTL::Texture* frameTexture) {
  const std::optional<uint32_t> textureSlot = GetSlot(surfaceTextureSlots, slotIndex);
  if (textureSlot.has_value() && frameTexture != nullptr &&
      GetSlot(textures, *textureSlot) == frameTexture) {
    SetSlot(textures, *textureSlot, NS::SharedPtr<MTL::Texture>());
  }
  SetSlot(surfaceTextureSlots, slotIndex, std::optional<uint32_t>());
}

Status MetalDevice::onCreateSurface(uint32_t slotIndex, const SurfaceDescriptor& descriptor) {
  const ScopedAutoreleasePool autoreleasePool;
  Result<std::unique_ptr<MetalSurface>> surface =
      MetalSurface::Create(impl_->device.get(), descriptor);
  if (surface.hasError()) {
    return std::move(surface).error();
  }

  SetSlot(impl_->surfaces, slotIndex, std::move(surface).result());
  SetSlot(impl_->surfaceTextureSlots, slotIndex, std::optional<uint32_t>());
  return OkStatus();
}

Result<SurfaceCapabilities> MetalDevice::onSurfaceCapabilities(uint32_t slotIndex) const {
  const MetalSurface* surface = impl_->surfaceAt(slotIndex);
  if (surface == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("surface slot {} has no Metal layer", slotIndex)};
  }
  return surface->capabilities();
}

Status MetalDevice::onConfigureSurface(uint32_t slotIndex,
                                       const SurfaceConfiguration& configuration) {
  const ScopedAutoreleasePool autoreleasePool;
  MetalSurface* surface = impl_->surfaceAt(slotIndex);
  if (surface == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("surface slot {} has no Metal layer", slotIndex)};
  }
  return surface->configure(configuration);
}

Result<SurfaceStatus> MetalDevice::onAcquireCurrentTexture(uint32_t slotIndex,
                                                           uint32_t textureSlotIndex) {
  const ScopedAutoreleasePool autoreleasePool;
  MetalSurface* surface = impl_->surfaceAt(slotIndex);
  if (surface == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("surface slot {} has no Metal layer", slotIndex)};
  }
  if (isLost()) {
    // Nothing drawn on a lost root can be shown, so no frame is handed out, and the caller learns
    // that from the status rather than from the present that would have refused it.
    return SurfaceStatus::DeviceLost;
  }

  Result<SurfaceStatus> status = surface->acquire();
  if (status.hasError()) {
    return status;
  }

  MTL::Texture* frameTexture = surface->currentTexture();
  if (frameTexture == nullptr) {
    return status;  // No frame came back; the runtime releases the slot it proposed.
  }

  SetSlot(impl_->textures, textureSlotIndex, NS::RetainPtr(frameTexture));
  SetSlot(impl_->textureUploadSerials, textureSlotIndex, uint64_t{0});
  SetSlot(impl_->surfaceTextureSlots, slotIndex, std::optional<uint32_t>(textureSlotIndex));
  return status;
}

Result<SurfaceStatus> MetalDevice::onPresentSurface(uint32_t slotIndex) {
  const ScopedAutoreleasePool autoreleasePool;
  MetalSurface* surface = impl_->surfaceAt(slotIndex);
  if (surface == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("surface slot {} has no Metal layer", slotIndex)};
  }

  // Read before anything below can release the drawable: every path from here has to clear the
  // texture slot this frame occupies, and a released drawable no longer names its texture. Only
  // its address is compared afterwards, against a slot that owns whatever texture it holds.
  const MTL::Texture* frameTexture = surface->currentTexture();

  // Handing a drawable to the layer shows it as it is at that moment, so the frame's own work
  // has to have finished first. Metal offers no way to order that from here once the frame has
  // been submitted - scheduling the present on a later command buffer would not do it, because a
  // present fires when its command buffer is scheduled rather than when it completes - so the
  // wait is explicit. It waits on the work that named this frame rather than on whatever the
  // device submitted most recently, which stop being the same thing the moment a caller submits
  // anything else between drawing the frame and presenting it.
  const std::optional<uint32_t> textureSlot = GetSlot(impl_->surfaceTextureSlots, slotIndex);
  const uint64_t frameSerial = textureSlot.has_value() ? lastTextureUseSerial(*textureSlot) : 0;
  // The wait lasts while the frame's work, or the work it waits behind, keeps progressing.
  if (frameSerial > completedSerial()) {
    const SerialWaitResult frameWait = waitForSerialUnlessStalled(
        frameSerial, std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::duration<double>(impl_->presentCompletionTimeoutSeconds)));
    if (frameWait.end == SerialWaitEnd::Stalled && !isLost()) {
      // A frame whose work stopped progressing for the whole bound cannot be shown, and the
      // queue holding it has stopped answering: declared here, the loss fails every later frame
      // at once, and releases work another device's queue holds behind this device's.
      markLostAfterWaitTimeout(DeviceLostWaitSite::Present, frameWait.waited,
                               "a frame's work made no progress within the present bound");
    }
  }
  // A lost root is checked after the wait, and whether or not there was one: a submission that
  // failed on the GPU declares the loss and then completes its serial, so a frame whose own work
  // failed reads as finished. A frame whose work did not finish has declared the loss above, so
  // this is every frame that cannot be shown.
  if (isLost()) {
    // The frame is the layer's either way; the caller is told the frame it drew is not showing.
    surface->abandon();
    impl_->releaseFrameTextureSlot(slotIndex, frameTexture);
    return SurfaceStatus::DeviceLost;
  }

  Result<SurfaceStatus> status = surface->present();
  impl_->releaseFrameTextureSlot(slotIndex, frameTexture);
  return status;
}

void MetalDevice::onAbandonCurrentTexture(uint32_t slotIndex) {
  const ScopedAutoreleasePool autoreleasePool;
  MetalSurface* surface = impl_->surfaceAt(slotIndex);
  if (surface == nullptr) {
    return;
  }

  const MTL::Texture* frameTexture = surface->currentTexture();
  surface->abandon();
  impl_->releaseFrameTextureSlot(slotIndex, frameTexture);
}

void MetalDevice::onDestroySurface(uint32_t slotIndex) {
  const ScopedAutoreleasePool autoreleasePool;
  SetSlot(impl_->surfaceTextureSlots, slotIndex, std::optional<uint32_t>());
  SetSlot(impl_->surfaces, slotIndex, std::unique_ptr<MetalSurface>());
}

// ---------------------------------------------------------------------------
// Host buffer mapping
// ---------------------------------------------------------------------------

namespace {

/// The Metal answers behind a mapping: where a buffer's bytes are, how far submission has got,
/// and whether anything is still worth waiting for.
class MetalMappingHost final : public BufferMappingHost {
public:
  /// @param device Device whose submissions decide readiness; must outlive this host.
  /// @param buffers Buffer slot table of \p device.
  /// @param completionState Completion record of \p device, read for its error flag.
  MetalMappingHost(MetalDevice& device, const std::vector<NS::SharedPtr<MTL::Buffer>>& buffers,
                   std::shared_ptr<CompletionState> completionState)
      : device_(device), buffers_(buffers), completionState_(std::move(completionState)) {}

  std::span<const uint8_t> mappableBytes(uint32_t bufferSlotIndex) const override {
    MTL::Buffer* buffer = GetSlot(buffers_, bufferSlotIndex);
    if (buffer == nullptr) {
      return {};
    }
    // Shared and managed buffers both expose a CPU-addressable copy, and a submission that wrote
    // a buffer synchronizes that copy before it reports completion, so waiting for the serial is
    // what makes these bytes the finished contents rather than a stale mirror.
    return std::span<const uint8_t>(static_cast<const uint8_t*>(buffer->contents()),
                                    static_cast<size_t>(buffer->length()));
  }

  uint64_t completedSubmissionSerial() const override { return device_.completedSerial(); }

  MapWaitKind waitForSubmission(uint64_t serial, double sliceSeconds) override {
    if (device_.completedSerial() >= serial) {
      // Already done, so the wait below would return without blocking on anything; saying it used
      // a completion signal would credit the statistics with a wait that never happened.
      return MapWaitKind::Polled;
    }
    // The serial wait sleeps until the completion handler publishes the serial.
    (void)device_.waitForSerial(serial, sliceSeconds);
    return MapWaitKind::CompletionEvent;
  }

  bool deviceLost() const override {
    // A failed command buffer still runs its completion handler and still advances the completed
    // serial, so the error flag is what separates "the work finished" from "the work stopped".
    // A loss declared anywhere over the root, by another device's wait or by the caller, ends
    // this device's mappings the same way: the bytes cannot be trusted either way.
    return completionState_->hadError.load(std::memory_order_acquire) || device_.isLost();
  }

private:
  MetalDevice& device_;  //!< Device whose submissions decide readiness.
  const std::vector<NS::SharedPtr<MTL::Buffer>>& buffers_;  //!< Buffer slot table.
  std::shared_ptr<CompletionState> completionState_;        //!< Completion counters and error flag.
};

}  // namespace

Status MetalDevice::onMapBufferAsync(uint32_t mappingSlotIndex, uint32_t bufferSlotIndex,
                                     MapMode /*mode*/, uint64_t offsetBytes, uint64_t byteCount) {
  const ScopedAutoreleasePool autoreleasePool;
  if (!impl_->mappingTable) {
    impl_->mappingHost =
        std::make_unique<MetalMappingHost>(*this, impl_->buffers, impl_->completionState);
    impl_->mappingTable = std::make_unique<BufferMappingTable>(*impl_->mappingHost);
  }
  // A queued write has no serial yet: it is applied at the start of whichever submission happens
  // next, which can be unrelated work, so it would change the mapped bytes after the mapping had
  // already reported itself ready. Readiness cannot express that, so the mapping is refused until
  // the queue drains.
  if (impl_->hasPendingWrite(GetSlot(impl_->buffers, bufferSlotIndex), nullptr)) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("mapBufferAsync: buffer (slot {}) has a queued write that has not "
                                "been applied yet; submit before mapping",
                                bufferSlotIndex)};
  }
  // A mapping observes work that was already submitted, so the serial is taken now rather than
  // when the wait starts: a submission issued after this call belongs to a later mapping.
  const uint64_t readySerial = std::max(bufferLastUseSerial(bufferSlotIndex),
                                        GetSlot(impl_->bufferUploadSerials, bufferSlotIndex));
  return impl_->mappingTable->begin(mappingSlotIndex, bufferSlotIndex, offsetBytes, byteCount,
                                    readySerial);
}

MapSliceReport MetalDevice::onWaitMappingSlice(uint32_t mappingSlotIndex, double sliceSeconds) {
  const ScopedAutoreleasePool autoreleasePool;
  if (!impl_->mappingTable) {
    return MapSliceReport{.state = MapSliceState::Failed, .waitKind = MapWaitKind::Polled};
  }
  return impl_->mappingTable->waitSlice(mappingSlotIndex, sliceSeconds);
}

Result<std::span<const uint8_t>> MetalDevice::onMappedBytes(uint32_t mappingSlotIndex) const {
  const ScopedAutoreleasePool autoreleasePool;
  if (!impl_->mappingTable) {
    return GpuError{GpuErrorType::InvalidHandle, "mappedBytes: this device has no open mappings"};
  }
  return impl_->mappingTable->bytes(mappingSlotIndex);
}

void MetalDevice::onUnmapBuffer(uint32_t mappingSlotIndex) {
  if (impl_->mappingTable) {
    impl_->mappingTable->release(mappingSlotIndex);
  }
}

}  // namespace donner::gpu::metal
