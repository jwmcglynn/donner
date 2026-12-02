#pragma once
/// @file
/// \c donner::gpu::metal::MetalDevice - the Metal backend for the Donner GPU runtime.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "donner/gpu/Device.h"
#include "donner/gpu/GpuLimits.h"

namespace donner::gpu::metal {

class MetalDevice;

/**
 * A steady clock that a test moves by hand, in place of the system's steady clock, for the devices
 * it is installed on with \ref MetalDevice::setProgressClockForTest.
 *
 * It starts at the steady clock's reading when it is constructed and then moves only when
 * \ref advance is called, so a case decides exactly how much time a wait sees pass between the
 * events it orders, however slowly a loaded machine runs them. Advancing it wakes every wait on
 * the devices it is installed on, which then judges its bounds again at the new time.
 *
 * Thread-safe: any thread may read or advance it, including the GPU's completion handlers, which
 * read it to stamp progress.
 */
class TestProgressClock {
public:
  using Clock = std::chrono::steady_clock;  //!< The clock whose time points it reports.

  TestProgressClock();

  TestProgressClock(const TestProgressClock&) = delete;
  TestProgressClock& operator=(const TestProgressClock&) = delete;

  /// The current time on this clock.
  [[nodiscard]] Clock::time_point now() const;

  /// Moves this clock forward by \p duration, then wakes every wait on the devices it is installed
  /// on. When this returns, any look a wait takes at the time it judges by sees the new time.
  /// @param duration How far to move; a negative duration is ignored.
  void advance(Clock::duration duration);

private:
  friend class MetalDevice;

  /// Registers \p wake, run after each \ref advance. @param wake Wakes one device's waits.
  void addWaker(std::function<void()> wake);

  std::atomic<Clock::rep> ticks_;              //!< Current time, as steady-clock ticks.
  std::mutex wakersMutex_;                     //!< Guards \ref wakers_.
  std::vector<std::function<void()>> wakers_;  //!< One per device the clock is installed on.
};

/**
 * Metal backend of the Donner GPU runtime.
 *
 * Inherits every fail-closed validation check from \ref donner::gpu::Device; the `on*` hooks
 * receive only validated input and translate it to Metal objects. Any Metal-side failure (nil
 * object, compile error, encoder failure) fails closed with a \ref donner::gpu::GpuError; the
 * backend never crashes on such failures.
 *
 * Scope: host-visible buffers and textures, MSL shader modules, render pipelines with up to
 * \ref kMaxVertexBuffers vertex buffer layouts stepped per vertex or per instance, render passes
 * with color attachments, scissors and viewports, non-indexed and indexed (16- and 32-bit) draws
 * with instancing and base vertex, compute pipelines and passes over sampled and storage
 * textures, texture-to-buffer and texture-to-texture copies, queue writes, host buffer mapping,
 * and surface presentation. Resources bind through bind group 0 only; a submission that sets any
 * other group is refused. Bindings follow the deterministic argument-table mapping in
 * `donner/gpu/shader/MslBindingMap.h`: buffer binding `b` maps to Metal buffer index `1 + b`, and
 * texture and sampler bindings map directly. Vertex buffer layouts take the highest free
 * vertex-stage argument indices at or below 30, in slot order, skipping the length table and every
 * vertex-visible resource buffer; a pipeline whose vertex buffers do not fit is refused at
 * creation.
 *
 * Generated runtime-array reads use the exact declared binding sizes in a fixed length table.
 * Metal buffer index 0 is reserved for that table, so raw MSL this backend accepts must leave
 * index 0 free. Each immutable bind group caches the table; when the bound group changes it is
 * uploaded to every stage the active encoder has, deliberately without consulting the layout,
 * because the generated code's need for the table follows from the shader IR rather than from a
 * layout's binding types or visibility. Repeated draws and dispatches reuse that binding, and
 * each new pass binds it again. MSL modules must supply buffer interface metadata before native
 * compilation, including an explicitly empty list when no entry point uses buffers. Pipeline
 * creation checks the supplied facts against the layout's binding types and stage visibility.
 *
 * Presentation goes through a Core Animation Metal layer the embedder supplies and continues to
 * own: configuring sets the layer's pixel format, drawable extent, pacing and alpha compositing,
 * and each acquired frame is one of that layer's drawables, handed out only while it matches the
 * configured extent. Presenting waits for the frame's own submission to complete and then hands
 * the drawable over, because a drawable presented from a command buffer is shown when that
 * buffer is scheduled rather than when it completes, which would show a frame the GPU is still
 * drawing. A frame whose work cannot finish because the root is lost is abandoned, and the
 * present reports \ref SurfaceStatus::DeviceLost; so does an acquire on a lost root, which hands
 * out no frame. The layer hands out a small fixed number of drawables, so a frame that is neither
 * presented nor abandoned stalls the next acquisition until the layer gives up waiting.
 *
 * Queue writes update idle resources directly. Writes to resources an earlier submission still
 * uses are copied into bounded host storage and uploaded at the beginning of the next ordinary
 * submission. Repeated writes of the same resource range are coalesced. A batch adds one staging
 * allocation and no queue submission; Metal retains the staging buffer and destinations until
 * completion. Queued and in-flight uploads share a configurable byte budget, defaulting to
 * \ref kMaxBufferByteSize; at most 16,384 writes may await submission. Excess writes return
 * `LimitExceeded` without changing the batch. The budget counts logical upload bytes, excluding
 * row and alignment padding. Combined queued and in-flight packed staging also stays within
 * the larger of this budget and \ref kMaxBufferByteSize. Packing temporarily retains both the
 * host payload and native staging buffer. Managed resources may
 * have separate host and device backing, so physical RAM/VRAM usage also includes those copies
 * and driver overhead. Destroyed destinations drop unsubmitted writes; completion returns the
 * in-flight byte reservation.
 *
 * macOS buffer blits require four-byte-aligned offsets and sizes. An unaligned update instead
 * waits for that buffer's last use for as long as the work ahead of it keeps making progress. It
 * returns an error if this device has failed work, its root is lost, or that work makes no progress
 * for the `unalignedWriteTimeout` given to `Create` (five seconds by default); it never waits for
 * unrelated later submissions.
 *
 * Memory model: unified-memory resources use `MTLStorageModeShared`; other devices use
 * `MTLStorageModeManaged`. Managed CPU writes publish their ranges, and every submission
 * synchronizes its GPU-written buffers before reporting completion to host readers. Textures
 * reach the CPU through readback buffers, so unrelated buffers and textures need no scan.
 *
 * Threading: single-threaded use, matching \ref donner::gpu::Device's thread affinity. The thread
 * needs no autorelease pool of its own: every call drains the Objective-C objects it autoreleased
 * before it returns, so a plain worker thread keeps no frame's resources resident after the call
 * that used them. The one exception to single-threaded use is command-buffer completion handlers,
 * which Metal invokes on an internal queue; they touch only atomics, mutex-protected completion
 * state (the error string and the ordered completion watermark), and the root's shared loss
 * condition, observable through \ref completedSerial, \ref Device::waitForSerial,
 * \ref Device::isLost, and \ref lastErrorForTest. A handler that saw work fail also writes one
 * diagnostic line to stderr, after it has published everything a waiter reads.
 *
 * Every command buffer of a submission reports its outcome, and the submission completes once all
 * of them have. When any of them failed on the GPU, the submission failed: the root is declared
 * lost, with no wait site because the backend reported it, before the submission's serial is
 * reported complete. The completed serial advances only in serial order, so a serial seen complete
 * carries the outcome of every submission through it, whatever order their handlers ran in.
 * Mappings answer loss before readiness and serial waits give up at once, whichever device over
 * the root declared the loss, so teardown after a hang does not wait it out.
 *
 * Work in flight is bounded in command buffers: a submission that would leave more than
 * \ref kMaxCommandBuffersInFlight committed and uncompleted waits for room before it acquires any
 * native buffer, so acquisition never blocks inside Metal. The wait is bounded. It gives up when no
 * progress has been seen for five seconds, measured from the last progress rather than from the
 * start of the wait; progress is a command buffer of this device completing, or a completion on
 * another device while an uncompleted submission of this one still waits for that device's work.
 * Once that work completes, the other device's later completions no longer count. The wait also
 * gives up after sixty seconds in all. Either way the root is declared lost, attributed to the
 * queue wait, and the submission is refused without consuming a serial. Ordinary frames stay far
 * below the backstop and never wait. Another device's progress is sampled one hop deep: when that
 * device's own work in turn waits on a third device, the third device's completions do not count,
 * so a chain that progresses only at its far end for longer than the stall bound declares the loss.
 *
 * Every other wait that exists to detect a hung GPU judges a stall on that same progress clock
 * rather than giving the whole backlog a fixed budget: \ref Device::waitForSerialUnlessStalled,
 * the drain at teardown, a present's wait for its frame's work and an unaligned write's wait for
 * its busy buffer. A slow device that keeps completing work is never cut off, however long its
 * backlog, and a device that stops completing it is caught within the bound.
 *
 * The header is pure C++ (Objective-C state lives behind a pimpl) so it is includable from C++
 * tests; the implementation is Objective-C++.
 */
class MetalDevice final : public Device {
public:
  /// Native shader representation accepted by this device.
  ShaderSourceKind shaderSourceKind() const override { return ShaderSourceKind::Msl; }

  /// Most command buffers a device leaves uncompleted on the GPU at once. A submission that would
  /// exceed it first waits for earlier ones to complete. It is a backstop against runaway work
  /// rather than a pacing bound: ordinary frames stay far below it, and it is the ceiling the
  /// native queue imposed before, now with a wait that is bounded instead of one that is not.
  static constexpr uint64_t kMaxCommandBuffersInFlight = 512;

  /// Which memory model the backend builds its resources for.
  enum class MemoryModel : uint8_t {
    /// Take the model the Metal device reports. Production always uses this.
    Detected,
    /// Build for a device without unified memory whatever it reports, so the host-coherency
    /// steps that model needs are exercised on hardware that would otherwise never take them.
    ForceNonUnified,
  };

  /// What the system default Metal device supports, which every device \ref Create opens shares.
  struct SystemCapabilities {
    /// Largest width or height of a 2D texture the device allocates, from its GPU family and
    /// capped at \ref kMaxTextureDimension, the largest extent the runtime accepts.
    uint32_t maxTextureDimension2D = 0;
  };

  /// The GPU families a Metal device belongs to, as far as its 2D texture limit depends on them.
  struct GpuFamilies {
    /// Any Mac family. Every Metal device on macOS is in one, Apple silicon included.
    bool mac = false;
    /// Apple family 3 or later.
    bool apple3OrLater = false;
  };

  /**
   * Largest width or height of a 2D texture a device of \p families allocates, from Metal's
   * feature set tables: 16,384 for every Mac family and for Apple family 3 onward, and 8,192 for
   * the earlier Apple families. Capped at \ref kMaxTextureDimension.
   *
   * @param families Families the device belongs to.
   */
  static uint32_t MaxTextureDimension2DFor(GpuFamilies families);

  /**
   * Asks the system default Metal device, the one \ref Create opens, what it supports without
   * opening a runtime device over it.
   *
   * A backend root is selected before any device over it exists, and its limits have to be the
   * device's own rather than a portable fallback.
   *
   * @return The capabilities, or empty when no Metal device is available.
   */
  static std::optional<SystemCapabilities> QuerySystemCapabilities();

  /**
   * Creates a device on the system default Metal device. Returns nullptr if no Metal device is
   * available (for example on a CI host without a GPU).
   *
   * @param memoryModel Which memory model to build resources for; production leaves this
   *   detected, and a test forces the non-unified path to cover it on unified hardware.
   * @param uploadStagingByteBudget Maximum combined queued and in-flight logical payload bytes.
   *   Zero is invalid and returns nullptr. Each individual batch also fits \ref kMaxBufferByteSize.
   * @param unalignedWriteTimeout Longest an unaligned write to a busy buffer waits while the
   *   work ahead of it makes no progress. Must be between zero and five seconds; invalid bounds
   *   return nullptr.
   * @param lostState Loss condition to share with every other device selected over the same
   *   backend, or null for a private one only this device can set. The device reports it through
   *   \ref Device::isLost; the loss is declared by whoever observes it, such as a failed command
   *   buffer of this device or a context's bounded wait.
   */
  static std::unique_ptr<MetalDevice> Create(
      MemoryModel memoryModel = MemoryModel::Detected,
      uint64_t uploadStagingByteBudget = kMaxBufferByteSize,
      std::chrono::milliseconds unalignedWriteTimeout = std::chrono::seconds(5),
      std::shared_ptr<DeviceLostState> lostState = nullptr);

  /// Whether this device's resources are built for unified memory. Test accessor.
  [[nodiscard]] bool usesUnifiedMemoryForTest() const;

  /// How many buffer writes have published their range to the device copy. Test accessor.
  ///
  /// Counts CPU-written buffer ranges, including packed staging for buffer or texture uploads.
  /// Direct texture writes publish through `replaceRegion` and need no buffer-range publication.
  ///
  /// On unified memory nothing is published and this stays zero. The count exists because
  /// hardware that addresses one copy produces correct results whether or not the publication
  /// happened, so the results cannot show whether it did.
  [[nodiscard]] uint64_t hostWritePublishCountForTest() const;

  /// How many submissions have published the device's changes back to the host copy. Test
  /// accessor, for the same reason as above but in the other direction.
  [[nodiscard]] uint64_t deviceWritePublishCountForTest() const;

  /// Snapshot of upload bookkeeping for tests and performance measurements.
  struct WriteStats {
    size_t pendingWrites = 0;             //!< Coalesced writes awaiting a normal submission.
    uint64_t inFlightStagingBytes = 0;    //!< Packed staging bytes retained until GPU completion.
    uint64_t pendingStagingBytes = 0;     //!< Packed staging bytes reserved for those writes.
    uint64_t stagingAllocations = 0;      //!< Native upload staging allocations attempted.
    uint64_t submittedUploadBatches = 0;  //!< Ordinary submissions containing queued writes.
    uint64_t unalignedWriteWaits = 0;     //!< Resource waits needed by unaligned buffer writes.
  };

  /// Current queue-write counters. Does not wait or change device state.
  WriteStats writeStatsForTest() const;

  /// Pauses submitted GPU work at a shared event until \ref resumeSubmissionsForTest is called.
  /// A deterministic test seam for writes issued while an earlier submission is in flight. Each
  /// command buffer encoded while paused waits for its own turn, numbered from one in encoding
  /// order, so \ref releasePausedCommandBuffersForTest can let them run a few at a time.
  Status pauseSubmissionsForTest();

  /// Lets the first \p count command buffers encoded since \ref pauseSubmissionsForTest run and
  /// keeps the rest paused. It only signals a shared event, so another thread may call it while
  /// the device's own thread waits, provided that thread does not pause or resume meanwhile. Does
  /// nothing when no pause is active.
  /// @param count Command buffers to release, counted from the first one encoded while paused.
  void releasePausedCommandBuffersForTest(uint64_t count);

  /// Releases the event installed by \ref pauseSubmissionsForTest. Safe when no pause is active.
  void resumeSubmissionsForTest();

  /**
   * Makes one command buffer of the next submission report an execution error when it completes,
   * as a command buffer the GPU faulted on does, through the same completion path. A deterministic
   * test seam: a real fault cannot be produced on demand without hanging or corrupting the GPU.
   *
   * @param commandBufferIndex Index of the failing buffer within the submission; its last buffer
   *   when absent or past the end.
   */
  void failNextSubmissionForTest(std::optional<size_t> commandBufferIndex = std::nullopt);

  /// Parks the completion of the next submission when its handler runs, as a GPU that has not
  /// finished that work yet looks: the handler records its outcome but publishes nothing until
  /// \ref releaseHeldCompletionForTest. Later submissions complete normally meanwhile.
  void holdNextCompletionForTest();

  /// Calls \p hook after encoding and before committing the next submission while this device's
  /// exclusive-use scope is held. Test-only, one-shot.
  /// @param hook Invoked on the submitting thread.
  void setBeforeQueueSubmitHookForTest(std::function<void()> hook);

  /// Whether this build checks that one thread at a time is inside a device, aborting at the entry
  /// point a second thread uses. True in debug and sanitizer builds. Test accessor.
  static bool ChecksExclusiveUseForTest();

  /// Publishes the completion \ref holdNextCompletionForTest parked, from the calling thread, or
  /// lets it publish normally when its handler has not run yet. Safe when nothing is held, and
  /// callable from any thread while the device's own thread waits.
  void releaseHeldCompletionForTest();

  /// Bounds how long a present's wait for its frame's work may go without progress, in place of
  /// the five seconds it otherwise allows, so a case reaches the bound without spending it, and
  /// before the system's own timeout ends a command buffer that makes no progress.
  /// @param timeout Longest the wait sees no progress; zero or less restores the default.
  void setPresentCompletionTimeoutForTest(std::chrono::milliseconds timeout);

  /// Bounds how long a submission waits for room among the command buffers in flight while
  /// neither this device nor a device its waiting work depends on completes any, in place of the
  /// five seconds it otherwise allows.
  /// @param timeout Longest a wait sees no progress; zero or less restores the default.
  void setSubmissionStallTimeoutForTest(std::chrono::milliseconds timeout);

  /// Bounds how long one submission waits for room in all, in place of the sixty seconds it
  /// otherwise allows, however much progress it sees meanwhile.
  /// @param timeout Longest a wait lasts; zero or less restores the default.
  void setSubmissionWaitCapForTest(std::chrono::milliseconds timeout);

  /// How many submissions found too many command buffers in flight and waited for room, whether
  /// or not they were then committed. Test accessor, readable from any thread.
  [[nodiscard]] uint64_t commandBufferRoomWaitsForTest() const;

  /// Command buffers committed and not yet completed, as the backstop counts them. Test
  /// accessor, readable from any thread.
  [[nodiscard]] uint64_t commandBuffersInFlightForTest() const;

  /// Command buffers of this device whose completion handlers have run, counted as they leave
  /// \ref commandBuffersInFlightForTest. It only ever grows, so a case can wait for released work
  /// to complete without racing a submission that commits more work meanwhile. Test accessor,
  /// readable from any thread.
  [[nodiscard]] uint64_t commandBuffersCompletedForTest() const;

  /// How many times serial waits on this device have looked at its completion state, so a case
  /// can tell a wait that looks only when that state changes from one that keeps checking. Test
  /// accessor, readable from any thread.
  [[nodiscard]] uint64_t serialWaitLooksForTest() const;

  /**
   * Puts every wait of this device that is bounded in time on \p clock instead of the system's
   * steady clock: the progress clock that a wait for room, a serial wait that gives up on a stall
   * and a present judge a stall by, the cap on a wait for room, and the budget of a serial wait.
   * Progress is stamped on \p clock as well. A test seam: a case moves \p clock by hand, so the
   * bounds it checks are met at the events it orders rather than whenever a loaded machine
   * reaches them.
   *
   * While \p clock is installed, a wait sleeps until it is woken by a change in completion state
   * or by \ref TestProgressClock::advance, however much real time passes, so a case that forgets
   * to move the clock hangs rather than passing by luck. Install the same clock on every device a
   * case's waits depend on: a consumer's wait reads its producers' progress.
   *
   * A device on a test clock must not be used with \ref donner::gpu::Device::waitForTextureSource
   * or \ref donner::gpu::Device::waitForTextureSourceUnlessStalled: those waits live in the shared
   * layer and compare the steady clock against progress this device stamps on the test clock.
   *
   * @param clock Clock to judge by.
   * @return InvalidState when \p clock is null, when a clock is already installed, or once this
   *   device has submitted work, which is stamped on the clock it had.
   */
  Status setProgressClockForTest(std::shared_ptr<TestProgressClock> clock);

  /// When a wait on this device last looked at its completion state and found its work still
  /// pending, on the device's progress clock, or nothing when none has. Once this reaches a time
  /// a case moved the progress clock to, every wait on the device has judged its bounds at that
  /// time and is asleep again. Test accessor, readable from any thread.
  [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> lastPendingWaitLookForTest()
      const;

  /// Waits until \p count submissions have had all their completion handlers run on this device,
  /// parked ones included. Test seam for ordering completions deterministically.
  /// @param count Submissions to wait for. @param timeoutSeconds Longest to wait.
  /// @return True once that many have.
  [[nodiscard]] bool waitForCompletionHandlersForTest(uint64_t count, double timeoutSeconds) const;

  /// Destructor; releases all Metal objects still alive.
  ~MetalDevice() override;

  /// Serial of the most recent submission whose Metal command buffer has completed on the GPU
  /// (0 if none). Updated by completion handlers, which may run on another thread.
  uint64_t completedSerial() const override;

  /**
   * Copies the full contents of \p buffer back to the host and returns the bytes.
   *
   * Synchronous test and diagnostic readback, outside the asynchronous mapping API
   * (\ref donner::gpu::Device::mapBufferAsync): it validates device identity, slot liveness, and
   * the handle generation, then reads the shared-storage Metal buffer contents directly. Callers
   * must ensure relevant GPU work has completed first (see \ref Device::waitForSerial). Queued
   * writes become visible after a subsequent ordinary submission completes; this accessor does
   * not submit them.
   *
   * @param buffer Buffer to read back; must be a live buffer of this device.
   */
  Result<std::vector<uint8_t>> readBackBuffer(const Buffer& buffer);

  /// Native texture access reported by Metal, exposed for allocation-contract tests.
  struct NativeTextureUsage {
    bool shaderRead = false;    //!< Native shader-read usage.
    bool shaderWrite = false;   //!< Native shader-write usage.
    bool renderTarget = false;  //!< Native render-target usage.
  };

  /// Reads native usage after validating the texture's device, liveness, and generation.
  /// @param texture A live texture owned by this device.
  Result<NativeTextureUsage> textureUsageForTest(const Texture& texture) const;

  /// Message of the most recent asynchronous command-buffer execution error captured by a
  /// completion handler, or an empty string if none occurred. Test/diagnostic accessor.
  std::string lastErrorForTest() const;

protected:
  /// Identifies the `MTLDevice` this device records against, so a sibling device over the same
  /// `MTLDevice` can register its textures.
  BackendDeviceIdentity backendDeviceIdentity() const override;

  /**
   * Exports the texture in \p slotIndex. Every device over the system device submits to its own
   * command queue, so registrations are ordered by waiting for this device's work to complete;
   * the export carries the completion counter and error flag the command-buffer handlers set.
   *
   * @param slotIndex Validated live texture slot.
   */
  Result<BackendTextureExport> onExportTexture(uint32_t slotIndex) override;

  /**
   * Names another device's exported texture in \p slotIndex, refusing one created by a different
   * `MTLDevice` object, which Metal would not accept in this device's command buffers.
   *
   * @param slotIndex Slot the registration occupies.
   * @param backing The producer's export.
   */
  Status onRegisterTexture(uint32_t slotIndex, const ExportedTextureBacking& backing) override;

  /// Whether the write just accepted for \p slotIndex was queued for the next submission because
  /// earlier work still used the texture. @param slotIndex Validated live texture slot.
  bool onTextureWritePending(uint32_t slotIndex) const override;

  Status onCreateBuffer(uint32_t slotIndex, const BufferDescriptor& descriptor) override;
  Status onCreateTexture(uint32_t slotIndex, const TextureDescriptor& descriptor) override;
  Status onCreateTextureView(uint32_t slotIndex, uint32_t textureSlotIndex,
                             const TextureViewDescriptor& descriptor) override;
  Status onCreateSampler(uint32_t slotIndex, const SamplerDescriptor& descriptor) override;
  Status onCreateBindGroupLayout(uint32_t slotIndex,
                                 const BindGroupLayoutDescriptor& descriptor) override;
  Status onCreateBindGroup(uint32_t slotIndex, const BindGroupDescriptor& descriptor) override;
  Status onCreatePipelineLayout(uint32_t slotIndex,
                                const PipelineLayoutDescriptor& descriptor) override;
  Status onCreateShaderModule(uint32_t slotIndex,
                              const ShaderModuleDescriptor& descriptor) override;
  Status onCreateRenderPipeline(uint32_t slotIndex,
                                const RenderPipelineDescriptor& descriptor) override;
  Status onCreateComputePipeline(uint32_t slotIndex,
                                 const ComputePipelineDescriptor& descriptor) override;
  void onRetireBuffer(uint32_t slotIndex) override;
  void onRetireTexture(uint32_t slotIndex) override;
  void onDestroyResource(std::string_view resourceName, uint32_t slotIndex) override;
  Status onWriteBuffer(uint32_t slotIndex, uint64_t offsetBytes,
                       std::span<const uint8_t> data) override;
  Status onWriteTexture(uint32_t slotIndex, std::span<const uint8_t> data,
                        const TexelCopyBufferLayout& dataLayout, const Extent2d& writeSize,
                        const Origin2d& destinationOrigin) override;
  Status onSubmit(uint64_t submissionSerial,
                  std::span<const SubmittedCommandBuffer> commandBuffers) override;
  /// Places a GPU wait on each producer's completion event at the start of the submission's
  /// first command buffer, one per producer at the latest serial it needs, then submits.
  Status onSubmitAfterSources(uint64_t submissionSerial,
                              std::span<const SubmittedCommandBuffer> commandBuffers,
                              std::span<const SourceWait> waits) override;
  Status onCreateSurface(uint32_t slotIndex, const SurfaceDescriptor& descriptor) override;
  Result<SurfaceCapabilities> onSurfaceCapabilities(uint32_t slotIndex) const override;
  Status onConfigureSurface(uint32_t slotIndex, const SurfaceConfiguration& configuration) override;
  Result<SurfaceStatus> onAcquireCurrentTexture(uint32_t slotIndex,
                                                uint32_t textureSlotIndex) override;
  Result<SurfaceStatus> onPresentSurface(uint32_t slotIndex) override;
  void onAbandonCurrentTexture(uint32_t slotIndex) override;
  void onDestroySurface(uint32_t slotIndex) override;

  // Host buffer mapping. Every buffer is already host-visible, so a mapping is the wait for the
  // work that fills it plus a bounds-checked view of its contents; the shared mapping table owns
  // that bookkeeping and this backend answers only the Metal-specific facts.
  Status onMapBufferAsync(uint32_t mappingSlotIndex, uint32_t bufferSlotIndex, MapMode mode,
                          uint64_t offsetBytes, uint64_t byteCount) override;
  MapSliceReport onWaitMappingSlice(uint32_t mappingSlotIndex, double sliceSeconds) override;

  /**
   * Sleeps until the completion counter reaches \p serial, the budget runs out, a completed
   * command buffer reports an execution error (see \ref lastErrorForTest), or the root is
   * declared lost. Completion handlers run on a Metal-internal thread and wake the wait each time
   * a command buffer completes or a serial is published, so it returns as soon as the work does.
   *
   * @param serial Submission serial to wait for.
   * @param timeoutSeconds Longest to wait, in seconds.
   */
  bool onWaitForSerial(uint64_t serial, double timeoutSeconds) override;

  /**
   * Waits for \p serial on the progress clock the backstop on work in flight uses: the wait gives
   * up once neither this device nor a producer its uncompleted work waits on has made progress
   * for \p stallBound, measured from that progress. Woken by every command buffer that completes,
   * every serial published and a declared loss.
   *
   * @param serial Submission serial to wait for.
   * @param stallBound Longest the work may go without progress.
   */
  SerialWaitResult onWaitForSerialUnlessStalled(uint64_t serial,
                                                std::chrono::milliseconds stallBound) override;

  /// The latest progress of this device and of the producers its uncompleted submissions wait
  /// on, as the backstop on work in flight measures it.
  std::optional<std::chrono::steady_clock::time_point> onLastProgress() override;

  Result<std::span<const uint8_t>> onMappedBytes(uint32_t mappingSlotIndex) const override;
  void onUnmapBuffer(uint32_t mappingSlotIndex) override;

private:
  /// Constructs an empty device; \ref Create attaches the Metal device.
  MetalDevice();

  struct Impl;  //!< Objective-C++ state (Metal objects and slot tables); defined in the .mm.
  std::unique_ptr<Impl> impl_;
};

}  // namespace donner::gpu::metal
