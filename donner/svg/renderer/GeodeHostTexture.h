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
 * Validation. The texture must be one \p device created (not a registration of another device's
 * export and not a frame acquired from a surface), be `RGBA8Unorm` with premultiplied alpha, allow
 * `TextureUsage::Sampled`, and be at least \p dimensions large. Every runtime texture is
 * two-dimensional with one layer and one mip level. A texture that fails these checks still yields
 * a frame and a lease, but the frame paints nothing and is counted, and the lease retires as usual.
 *
 * Device scope. "Device" means the \ref GeodeDevice context passed here, and only renderers on
 * that context sample the frame. Several contexts never share one runtime device: every context,
 * including each one made over the same selected root or physical device, renders through a
 * runtime device of its own, so a renderer on any other context paints nothing for the frame and
 * counts it. Retirement belongs to \p device as well: only its document draws,
 * \ref GeodeDevice::processHostTextureRetirements and teardown retire the loan and run the
 * callback. Device loss is shared by every context over one physical device, and retires the frames
 * of each of them.
 *
 * Ownership. The handle moves into the frame. Donner holds it until every reference to the frame
 * is gone and every submission that sampled it has completed, or until \p device is lost or torn
 * down. The lease then retires: \ref HostTextureLease::retired becomes true,
 * \ref HostTextureLease::reclaimTexture returns the handle, and \p onRetired runs once.
 *
 * When callbacks run. Only on \p device's thread, from
 * \ref GeodeDevice::processHostTextureRetirements, which `RendererGeode::drawDocument` calls after
 * each document draw, or from \p device's teardown. Renderer teardown and compositor frames never
 * run callbacks or wait for the GPU. A host that composites with `CompositorController` and never
 * calls `drawDocument` must call \ref GeodeDevice::processHostTextureRetirements between frames.
 * Donner holds no document access when it runs a callback; a host that holds its own access around
 * those calls does so by its own choice.
 *
 * What a callback may do. It may reclaim the texture, write it on \p device's queue, wrap it again
 * and bind the new frame (taking document access itself), and drop the renderer or its own last
 * reference to \p device, which then tears down once the current call returns. It must not block
 * on other threads, must not call \ref GeodeDevice::processHostTextureRetirements or draw a
 * document, and when it runs during \p device's teardown it must not use \p device at all.
 *
 * Ordering. Call on the thread that owns \p device. Submit every write to the texture on the
 * device's queue before binding the frame, and do not write the texture again until its lease
 * retires; put the next frame in another texture. Textures never cross threads or workers.
 * WebAssembly builds refuse every host texture: the frame paints nothing and is counted.
 *
 * @param device Device that owns \p texture and draws the frame.
 * @param texture Host texture; its handle moves into the frame.
 * @param dimensions Pixel size of the content, anchored at the texture origin.
 * @param onRetired Called exactly once when Donner will never sample the texture again, as
 *   described above. May be empty.
 */
HostTextureFrame WrapHostTexture(GeodeDevice& device, gpu::Texture texture, Vector2i dimensions,
                                 std::function<void()> onRetired = {});

}  // namespace donner::geode
