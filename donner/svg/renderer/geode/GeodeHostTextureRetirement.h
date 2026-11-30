#pragma once
/// @file
/// \c donner::geode::HostTextureLease and \c donner::geode::GeodeHostTextureRetirement - textures a
/// host lends to Donner, and when Donner hands them back.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "donner/gpu/Handles.h"

namespace donner::geode {

class GeodeHostTextureRetirement;

/**
 * Thread-safe retirement state of a texture a host lent to Donner with \ref WrapHostTexture.
 *
 * The lease retires once Donner will never sample the texture again: every reference to the
 * wrapped frame is gone and every submission that sampled it has completed, or the device that
 * owns the texture was lost or torn down. The texture handle then comes back to the host through
 * \ref reclaimTexture, and the callback given to \ref WrapHostTexture runs exactly once.
 */
class HostTextureLease {
public:
  /// Creates a lease that runs \p onRetired once when it retires.
  /// @param onRetired Called without document access held; may be empty.
  explicit HostTextureLease(std::function<void()> onRetired) : onRetired_(std::move(onRetired)) {}

  HostTextureLease(const HostTextureLease&) = delete;
  HostTextureLease& operator=(const HostTextureLease&) = delete;

  /// True once Donner will never sample the texture again. Any thread may ask.
  [[nodiscard]] bool retired() const { return retired_.load(std::memory_order_acquire); }

  /**
   * Hands the lent texture handle back to the host once the lease has retired, so the host can
   * write it again or reuse it for another frame. Returns a null handle before retirement and after
   * the first call. A handle returned after its device was lost or torn down names nothing usable.
   */
  [[nodiscard]] gpu::Texture reclaimTexture();

private:
  friend class GeodeHostTextureRetirement;

  std::atomic<bool> retired_ = false;
  std::mutex mutex_;
  gpu::Texture texture_;
  std::function<void()> onRetired_;
};

/// One lent texture: the handle Donner samples until the lease retires.
struct HostTextureLoan {
  /// The host's texture. Read and moved only on the thread that owns the device.
  gpu::Texture texture;
  /// Lease the texture goes back to.
  std::shared_ptr<HostTextureLease> lease;
  /// Retirement of the device the texture belongs to; empty once that device is gone.
  std::weak_ptr<GeodeHostTextureRetirement> retirement;
};

/**
 * The textures hosts lent to one Geode device, and their retirement.
 *
 * A loan is live while a wrapped frame names it. When the last reference to the frame goes, which
 * may happen on any thread, the loan is released here. The device's thread then retires it after
 * the submissions made so far complete, following the rule kept textures of decoded images
 * follow: a texture is let go only at a frame boundary that no open submission naming it precedes.
 * Device loss and device teardown retire every loan at once.
 *
 * Retiring moves the handle into the lease and marks it retired. The lease callbacks run
 * separately, in \ref notifyRetired, which callers invoke only where no document access is held.
 */
class GeodeHostTextureRetirement {
public:
  /// Loans waiting in each state. Test accessor.
  struct Counts {
    std::size_t outstanding = 0;  //!< Loans not retired yet, named by a frame or not.
    std::size_t released = 0;     //!< Released loans waiting for their submissions.
    std::size_t notify = 0;       //!< Retired leases whose callback has not run.
  };

  /// @param runtimeDeviceId Identity of the runtime device whose textures this takes.
  explicit GeodeHostTextureRetirement(uint64_t runtimeDeviceId)
      : runtimeDeviceId_(runtimeDeviceId) {}

  GeodeHostTextureRetirement(const GeodeHostTextureRetirement&) = delete;
  GeodeHostTextureRetirement& operator=(const GeodeHostTextureRetirement&) = delete;

  /// Identity of the runtime device whose textures this takes.
  [[nodiscard]] uint64_t runtimeDeviceId() const { return runtimeDeviceId_; }

  /**
   * Registers a loan of \p texture, which goes back to \p lease when it retires.
   *
   * @param self This retirement, so the loan can find it again.
   * @param texture Host texture.
   * @param lease Lease the texture returns to.
   */
  static std::shared_ptr<HostTextureLoan> Lend(
      const std::shared_ptr<GeodeHostTextureRetirement>& self, gpu::Texture texture,
      std::shared_ptr<HostTextureLease> lease);

  /// Nothing names \p loan any more. Any thread.
  /// @param loan Loan to release.
  void release(std::shared_ptr<HostTextureLoan> loan);

  /**
   * Retires the released loans whose submissions have completed. Call on the device's thread.
   * A loan released since the previous call waits for every submission made before this call.
   *
   * @param lastSubmittedSerial The device's last submission serial.
   * @param completedSerial The device's last completed submission serial.
   */
  void retireCompleted(uint64_t lastSubmittedSerial, uint64_t completedSerial);

  /// Retires every loan, live or released, because the device was lost or is being torn down.
  /// Call on the device's thread.
  void retireAll();

  /// Runs the callbacks of leases retired so far, each exactly once, with no lock held. Call only
  /// where no document access is held.
  void notifyRetired();

  /// Whether a released loan is waiting for its submissions, or a retired lease for its callback.
  [[nodiscard]] bool hasPending() const;

  /// Whether a released loan is still waiting for its submissions to complete, which only GPU
  /// progress resolves. A lease waiting only for its callback does not count.
  [[nodiscard]] bool hasAwaitingSubmissions() const;

  /// Loans in each state. Test accessor.
  [[nodiscard]] Counts countsForTesting() const;

private:
  struct Fenced {
    std::shared_ptr<HostTextureLoan> loan;
    uint64_t serial = 0;
  };

  /// Moves the loan's texture into its lease and queues the lease's callback. Holds \ref mutex_.
  void finishLocked(HostTextureLoan& loan);

  const uint64_t runtimeDeviceId_;
  mutable std::mutex mutex_;
  std::vector<std::weak_ptr<HostTextureLoan>> live_;
  std::vector<std::shared_ptr<HostTextureLoan>> released_;
  std::vector<Fenced> fenced_;
  std::vector<std::shared_ptr<HostTextureLease>> toNotify_;
};

}  // namespace donner::geode
