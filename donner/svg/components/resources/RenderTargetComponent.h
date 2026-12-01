#pragma once
/// @file

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>

#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/renderer/RendererImage.h"
#include "donner/svg/resources/ImageResource.h"

namespace donner::svg::components {

/**
 * One frame a host bound to a `foreignObject` element. It never changes once bound: binding a
 * new frame replaces the whole object, so a draw that holds a reference keeps sampling one
 * consistent image.
 *
 * A CPU frame keeps its pixels in the \ref ImageResource form `<image>` pixels use, tightly packed
 * with straight alpha, and holds a reservation for those bytes against the document's
 * decoded-image budget. A GPU frame keeps the backend texture and no CPU pixels.
 */
struct RenderTargetFrame {
  /// Create an empty frame with a fresh revision.
  RenderTargetFrame() : revision(NextRevision()) {}

  /// Release the pixels while their reservation is still held.
  ~RenderTargetFrame() { pixels.reset(); }

  RenderTargetFrame(const RenderTargetFrame&) = delete;
  RenderTargetFrame& operator=(const RenderTargetFrame&) = delete;

  /// CPU pixels, or empty for a GPU frame.
  std::optional<ImageResource> pixels;
  /// Backend texture, or null for a CPU frame.
  std::shared_ptr<const RendererTextureSnapshot> texture;
  /// Identity of these pixels, unique across documents, so backends that keep a converted or
  /// uploaded copy can tell a newly bound frame from the one they kept.
  std::uint64_t revision;
  /// Decoded-image budget reservation for \ref pixels, null for a GPU frame.
  std::shared_ptr<DecodedImageReservation> reservation;

private:
  static std::uint64_t NextRevision() {
    static std::atomic<std::uint64_t> nextRevision{1};
    return nextRevision.fetch_add(1, std::memory_order_relaxed);
  }
};

/**
 * The frame bound to a `foreignObject` element, present only while one is bound.
 *
 * Binding, replacing and clearing the frame change no style, layout or render-tree input. They
 * mark the element with \ref DirtyFlagsComponent::ContentFrame instead; see that flag for the
 * content-changed set.
 *
 * Compositor hint seam: every entity holding this component draws host content that can change
 * every frame, so a compositor should publish an animation hint for it and keep it on its own
 * layer. This component is the complete set of such entities.
 */
struct RenderTargetComponent {
  /// The bound frame, never null.
  std::shared_ptr<const RenderTargetFrame> frame;
};

/// Render target binding and drawing counts for one document, kept in its registry context.
struct RenderTargetCounters {
  /// Frames bound by `SVGForeignObjectElement::setRenderTarget`.
  std::uint64_t boundFrames = 0;
  /// Frames refused because their dimensions or row stride are invalid.
  std::uint64_t invalidFrames = 0;
  /// CPU frames refused by the document's decoded-image budget.
  std::uint64_t budgetRefusals = 0;
  /// Draws of a GPU frame that painted nothing: on a renderer that cannot sample it (TinySkia, a
  /// recorded concurrent-DOM draw, a renderer on another device) or for a frame that failed the
  /// device, format or usage checks or whose device was lost.
  std::uint64_t skippedTextureDraws = 0;
};

}  // namespace donner::svg::components
