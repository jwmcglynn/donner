#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "donner/base/Vector2.h"

namespace donner::svg {

/**
 * Alpha channel interpretation for pixel data.
 */
enum class AlphaType : uint8_t {
  Premultiplied,    //!< RGB channels are pre-multiplied by alpha.
  Unpremultiplied,  //!< RGB channels are independent of alpha (straight alpha).
};

/**
 * CPU-readable bitmap produced by a renderer snapshot.
 */
struct RendererBitmap {
  /// Pixel dimensions of the bitmap in device pixels.
  Vector2i dimensions = Vector2i::Zero();
  /// Raw RGBA8 pixel data; row starts are separated by \ref rowBytes.
  std::vector<uint8_t> pixels;
  /// Bytes between rows; allows alignment/padding differences between renderers.
  std::size_t rowBytes = 0;
  /// Alpha channel interpretation. Defaults to premultiplied; renderer snapshots
  /// (\ref RendererInterface::takeSnapshot) publish straight alpha.
  AlphaType alphaType = AlphaType::Premultiplied;

  /// Returns true if this bitmap has no pixel data.
  [[nodiscard]] bool empty() const {
    return dimensions.x <= 0 || dimensions.y <= 0 || pixels.empty();
  }
};

/// Backend type for \ref donner::svg::RendererTextureSnapshot "RendererTextureSnapshot" payloads.
enum class RendererTextureSnapshotBackend : uint8_t {
  Unknown,
  Geode,
};

/**
 * Backend-owned GPU texture snapshot produced by a renderer.
 *
 * The base type is intentionally backend-neutral so compositor/editor code can
 * carry texture payloads without depending on WebGPU, OpenGL, or any concrete
 * graphics API. Backends that support direct texture presentation return a
 * derived type from \ref RendererInterface::takeTextureSnapshot().
 */
class RendererTextureSnapshot {
public:
  virtual ~RendererTextureSnapshot() = default;

  /// Renderer backend that produced this texture.
  [[nodiscard]] virtual RendererTextureSnapshotBackend backend() const {
    return RendererTextureSnapshotBackend::Unknown;
  }

  /// Pixel dimensions of the texture in device pixels.
  [[nodiscard]] virtual Vector2i dimensions() const = 0;

  /// Alpha interpretation of the texture contents.
  [[nodiscard]] virtual AlphaType alphaType() const = 0;

  /**
   * Capture a CPU-readable copy of this texture.
   *
   * Backends that cannot read texture snapshots return an empty bitmap. The operation may submit
   * GPU work and block for completion, so presentation code should keep using the texture directly
   * and reserve readback for explicit capture, diagnostics, and tests.
   *
   * @return CPU-readable bitmap, or an empty bitmap when readback is unsupported.
   */
  [[nodiscard]] virtual RendererBitmap takeSnapshot() const { return RendererBitmap{}; }

  /// Capture CPU pixels while honoring cancellation before and after readback. GPU backends
  /// override this to poll cancellation throughout their bounded wait.
  /// @param shouldCancel Predicate returning true when the capture must be abandoned.
  [[nodiscard]] virtual RendererBitmap takeSnapshotInterruptibly(
      const std::function<bool()>& shouldCancel) const {
    if (shouldCancel && shouldCancel()) {
      return {};
    }
    RendererBitmap result = takeSnapshot();
    return shouldCancel && shouldCancel() ? RendererBitmap{} : std::move(result);
  }
};

/**
 * A rendered image that lives either in a backend GPU texture or in CPU pixels.
 *
 * Renderers return whichever form the active backend produces natively - a GPU backend hands back a
 * sampleable texture, a software backend hands back pixels - so callers do not have to pick a
 * rendering entry point per backend. A consumer that can sample a texture takes \ref
 * textureSnapshot and uses \ref bitmap only when it is null; a consumer that needs CPU pixels calls
 * \ref bitmap and pays a readback only when the image is GPU-resident.
 */
class RendererImage {
public:
  /// Constructs an empty image.
  RendererImage() = default;

  /**
   * Constructs a CPU-resident image.
   *
   * @param bitmap Rendered pixels. An empty bitmap yields an empty image.
   */
  explicit RendererImage(RendererBitmap bitmap) : bitmap_(std::move(bitmap)) {}

  /**
   * Constructs a GPU-resident image.
   *
   * @param texture Backend texture holding the rendered pixels. A null texture yields an empty
   *   image.
   */
  explicit RendererImage(std::shared_ptr<const RendererTextureSnapshot> texture)
      : texture_(std::move(texture)) {}

  /// Returns true when this image has no content.
  [[nodiscard]] bool empty() const { return texture_ == nullptr && bitmap_.empty(); }

  /// Pixel dimensions in device pixels, or zero when empty.
  [[nodiscard]] Vector2i dimensions() const {
    return texture_ != nullptr ? texture_->dimensions() : bitmap_.dimensions;
  }

  // There is deliberately no whole-image alphaType() accessor: a GPU-resident image's
  // texture stores premultiplied texels while bitmap() reads back straight alpha, so no
  // single answer describes both forms. Consumers read the alpha type off the form they
  // actually take: textureSnapshot()->alphaType() or bitmap().alphaType.

  /// The backend texture when this image is GPU-resident, or null when it is CPU pixels.
  [[nodiscard]] const std::shared_ptr<const RendererTextureSnapshot>& textureSnapshot() const {
    return texture_;
  }

  /**
   * CPU pixels for this image.
   *
   * A GPU-resident image is read back on the first call and the result cached, so a consumer that
   * only ever samples the texture never pays for a readback. The readback may submit GPU work and
   * block for completion.
   *
   * @return Rendered pixels, or an empty bitmap when the image is empty or readback is unsupported.
   */
  [[nodiscard]] const RendererBitmap& bitmap() const {
    if (texture_ != nullptr && !readbackAttempted_) {
      readbackAttempted_ = true;
      bitmap_ = texture_->takeSnapshot();
    }
    return bitmap_;
  }

  /**
   * Move the CPU pixels out of a CPU-resident image, leaving the image empty. A GPU-resident
   * image is not read back: it returns an empty bitmap and keeps its texture.
   *
   * @return The image's CPU pixels, or an empty bitmap for a GPU-resident image.
   */
  [[nodiscard]] RendererBitmap releaseBitmap() && {
    if (texture_ != nullptr) {
      return {};
    }
    return std::exchange(bitmap_, RendererBitmap{});
  }

private:
  std::shared_ptr<const RendererTextureSnapshot> texture_;
  mutable RendererBitmap bitmap_;
  mutable bool readbackAttempted_ = false;
};

}  // namespace donner::svg
