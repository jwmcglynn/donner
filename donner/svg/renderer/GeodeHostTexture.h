#pragma once
/// @file
/// \c donner::geode::WrapHostTexture - lend a host-owned GPU texture to a `<foreignObject>`.

#include <functional>
#include <memory>

#include "donner/base/Vector2.h"
#include "donner/gpu/Handles.h"
#include "donner/svg/renderer/RendererImage.h"
#include "donner/svg/renderer/geode/GeodeHostTextureRetirement.h"

namespace donner::geode {

class GeodeDevice;

/// A host texture wrapped for binding, and the lease that reports its retirement.
struct HostTextureFrame {
  /// Pass to `SVGForeignObjectElement::setRenderTarget`.
  svg::RendererImage frame;
  /// Query or keep for retirement; \ref HostTextureLease::reclaimTexture returns the texture.
  std::shared_ptr<HostTextureLease> lease;
};

/**
 * Wrap a host-owned texture as a frame for `SVGForeignObjectElement::setRenderTarget`. The frame
 * is sampled directly when a `RendererGeode` on \p device draws it: Donner never reads it back and
 * never uploads it. Any other renderer, including the TinySkia renderer, a renderer on another
 * device and a recorded concurrent-DOM draw, paints nothing for it and counts it.
 *
 * The texture must belong to \p device, be `RGBA8Unorm` with premultiplied alpha, allow
 * `TextureUsage::Sampled`, and be at least \p dimensions large. A texture that fails these checks
 * still yields a frame and a lease, but the frame paints nothing.
 *
 * Ownership. The handle moves into the frame. Donner holds it until every reference to the frame
 * is gone and every submission that sampled it has completed, or until \p device is lost or torn
 * down. The lease then retires: \ref HostTextureLease::retired becomes true,
 * \ref HostTextureLease::reclaimTexture returns the handle, and \p onRetired runs once.
 *
 * Ordering. Call on the thread that owns \p device. Submit every write to the texture on the
 * device's queue before binding the frame, and do not write the texture again until its lease
 * retires; put the next frame in another texture. Textures shared across devices or queues, and the
 * browser and Wasm path, are not supported.
 *
 * @param device Device that owns \p texture and draws the frame.
 * @param texture Host texture; its handle moves into the frame.
 * @param dimensions Pixel size of the content, anchored at the texture origin.
 * @param onRetired Called exactly once when Donner will never sample the texture again, on the
 *   device's thread and never under document access: from `GeodeDevice::processHostTextureRetirements`,
 *   which the renderer calls after each document draw and at its teardown, or from the device's
 *   teardown. It must not block and must not call document APIs.
 */
HostTextureFrame WrapHostTexture(GeodeDevice& device, gpu::Texture texture, Vector2i dimensions,
                                 std::function<void()> onRetired = {});

}  // namespace donner::geode
