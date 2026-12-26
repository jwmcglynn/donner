/// @file
/// Metal presentation: Core Animation layer configuration, drawable acquisition and present.

#include "donner/gpu/metal/MetalSurface.h"

#include <CoreGraphics/CGGeometry.h>
#include <objc/runtime.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <sstream>
#include <string>
#include <utility>

namespace donner::gpu::metal {

namespace {

/// Names an enum value through its stream operator, so a refusal says which value was refused.
/// @param value Value to name.
template <typename T>
std::string Describe(T value) {
  std::ostringstream stream;
  stream << value;
  return stream.str();
}

/// Metal pixel format for a presentation format, or nothing when the format is not one.
/// @param format Runtime texture format.
std::optional<MTL::PixelFormat> PresentationPixelFormat(TextureFormat format) {
  switch (format) {
    case TextureFormat::BGRA8Unorm: return MTL::PixelFormatBGRA8Unorm;
    case TextureFormat::RGBA8Unorm:
    case TextureFormat::R8Unorm:
    case TextureFormat::RGBA32Float: return std::nullopt;
  }
  return std::nullopt;
}

/// The Core Animation calls the backend makes that metal-cpp does not wrap. Derives from
/// `NS::Object` only to reach its protected typed message send; it has no instances.
class CoreAnimation : public NS::Object {
public:
  /// Whether \p object is a `CAMetalLayer`; false when it is null.
  /// @param object Objective-C object, or null.
  static bool IsMetalLayer(const void* object) {
    return sendMessage<BOOL>(object, sel_registerName("isKindOfClass:"),
                             objc_getClass("CAMetalLayer")) != NO;
  }

  /// Opens an explicit transaction whose layer changes do not animate.
  static void BeginTransaction() {
    const Class transaction = objc_getClass("CATransaction");
    sendMessage<void>(transaction, sel_registerName("begin"));
    sendMessage<void>(transaction, sel_registerName("setDisableActions:"), BOOL{YES});
  }

  /// Commits the transaction \ref BeginTransaction opened.
  static void CommitTransaction() {
    sendMessage<void>(objc_getClass("CATransaction"), sel_registerName("commit"));
  }

  /// Sets whether \p layer is composited as opaque.
  /// @param layer Layer to change. @param opaque Whether it is opaque.
  static void SetOpaque(CA::MetalLayer* layer, bool opaque) {
    sendMessage<void>(layer, sel_registerName("setOpaque:"), static_cast<BOOL>(opaque));
  }

  /// Bounds of \p layer, in points. @param layer Layer to read.
  static CGRect Bounds(const CA::MetalLayer* layer) {
    return sendMessage<CGRect>(layer, sel_registerName("bounds"));
  }

  /// Pixels per point of \p layer. @param layer Layer to read.
  static CGFloat ContentsScale(const CA::MetalLayer* layer) {
    return sendMessage<CGFloat>(layer, sel_registerName("contentsScale"));
  }
};

}  // namespace

Result<std::unique_ptr<MetalSurface>> MetalSurface::Create(MTL::Device* device,
                                                           const SurfaceDescriptor& descriptor) {
  if (device == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "createSurface: the Metal device is gone"};
  }
  if (descriptor.native.kind != NativeSurfaceKind::MetalLayer) {
    return GpuError{GpuErrorType::Unsupported,
                    std::format("createSurface: the Metal backend presents to a Core Animation "
                                "Metal layer, not to {}",
                                Describe(descriptor.native.kind))};
  }

  // The embedding boundary is trusted to hand over an Objective-C object: sending isKindOfClass:
  // to a pointer that is not one is undefined, so this check catches an object of the wrong
  // class, not an arbitrary pointer. Nothing below is a defence against a hostile embedder.
  if (!CoreAnimation::IsMetalLayer(descriptor.native.display)) {
    return GpuError{GpuErrorType::InvalidDescriptor,
                    std::format("createSurface: the platform object of '{}' is not a "
                                "CAMetalLayer",
                                std::string_view(descriptor.label))};
  }

  auto* layer = static_cast<CA::MetalLayer*>(descriptor.native.display);
  layer->setDevice(device);
  return std::unique_ptr<MetalSurface>(new MetalSurface(device, layer));
}

MetalSurface::MetalSurface(MTL::Device* device, CA::MetalLayer* layer)
    : device_(NS::RetainPtr(device)), layer_(NS::RetainPtr(layer)) {}

MetalSurface::~MetalSurface() {
  abandon();
}

SurfaceCapabilities MetalSurface::capabilities() const {
  // Core Animation displays a Metal layer in a fixed set of pixel formats; of the formats this
  // runtime defines, only 8-bit BGRA is one of them. Mailbox pacing is absent because a layer
  // queues its drawables and reclaims them in order, and Inherit alpha compositing is absent
  // because a layer is either opaque or premultiplied with nothing to inherit from.
  return SurfaceCapabilities{{TextureFormat::BGRA8Unorm},
                             TextureUsage::RenderAttachment | TextureUsage::Sampled |
                                 TextureUsage::CopySrc | TextureUsage::CopyDst,
                             {PresentMode::Fifo, PresentMode::Immediate},
                             {SurfaceAlphaMode::Opaque, SurfaceAlphaMode::Premultiplied}};
}

Status MetalSurface::configure(const SurfaceConfiguration& configuration) {
  // Checked against what this surface reports rather than against a second list, so a
  // configuration is accepted exactly when capabilities() said it would be.
  const SurfaceCapabilities supported = capabilities();
  if (std::ranges::find(supported.formats, configuration.format) == supported.formats.end()) {
    return GpuError{GpuErrorType::Unsupported,
                    std::format("configureSurface: a Metal layer does not present {}",
                                Describe(configuration.format))};
  }
  if (!HasAllFlags(supported.usages, configuration.usage)) {
    return GpuError{GpuErrorType::Unsupported,
                    "configureSurface: a Metal layer's drawables do not carry every requested "
                    "usage"};
  }
  if (std::ranges::find(supported.presentModes, configuration.presentMode) ==
      supported.presentModes.end()) {
    return GpuError{GpuErrorType::Unsupported,
                    std::format("configureSurface: a Metal layer does not pace frames as {}",
                                Describe(configuration.presentMode))};
  }
  if (std::ranges::find(supported.alphaModes, configuration.alphaMode) ==
      supported.alphaModes.end()) {
    return GpuError{GpuErrorType::Unsupported,
                    std::format("configureSurface: a Metal layer does not composite alpha as {}",
                                Describe(configuration.alphaMode))};
  }

  const std::optional<MTL::PixelFormat> pixelFormat = PresentationPixelFormat(configuration.format);
  if (!pixelFormat.has_value()) {
    return GpuError{GpuErrorType::Unsupported,
                    std::format("configureSurface: no Metal pixel format presents {}",
                                Describe(configuration.format))};
  }

  // A frame taken under the configuration being replaced is sized and formatted for a layer that
  // will not exist a line from now, so it goes back before the layer changes shape.
  abandon();

  // Setting a layer property opens an implicit transaction that is committed by the run loop of
  // the thread that opened it. A renderer thread has no run loop, so an implicit transaction is
  // never committed and the layer keeps its old drawable extent; an explicit transaction is what
  // makes a reconfiguration take effect wherever this runs.
  CoreAnimation::BeginTransaction();
  layer_->setDevice(device_.get());
  layer_->setPixelFormat(*pixelFormat);
  layer_->setDrawableSize(CGSizeMake(static_cast<CGFloat>(configuration.size.width),
                                     static_cast<CGFloat>(configuration.size.height)));
  // A drawable used only as a render attachment can stay in the form Core Animation displays
  // directly; sampling from it, or copying either way, needs the general form instead.
  layer_->setFramebufferOnly(configuration.usage == TextureUsage::RenderAttachment);
  CoreAnimation::SetOpaque(layer_.get(), configuration.alphaMode == SurfaceAlphaMode::Opaque);
  layer_->setDisplaySyncEnabled(configuration.presentMode != PresentMode::Immediate);
  CoreAnimation::CommitTransaction();

  configuration_ = configuration;
  return OkStatus();
}

Result<SurfaceStatus> MetalSurface::acquire() {
  if (!configuration_.has_value()) {
    return GpuError{GpuErrorType::InvalidState,
                    "acquireCurrentTexture: the Metal layer has not been configured"};
  }
  if (drawable_) {
    return GpuError{GpuErrorType::InvalidState,
                    "acquireCurrentTexture: the layer is still holding the frame it handed out"};
  }
  if (layer_->device() != device_.get()) {
    // The layer was rebound to another device, or to none, so the frames it hands out are no
    // longer ours to draw with. A new surface over a fresh layer is the only way back.
    return SurfaceStatus::Lost;
  }

  const SurfaceStatus status =
      hasOutgrownItsConfiguration() ? SurfaceStatus::Outdated : SurfaceStatus::Success;

  CA::MetalDrawable* drawable = layer_->nextDrawable();
  if (drawable == nullptr) {
    // A layer hands out a small fixed number of drawables and waits for one to come back rather
    // than blocking a frame loop indefinitely; the caller retries on the next frame.
    return SurfaceStatus::Timeout;
  }
  const MTL::Texture* texture = drawable->texture();
  if (texture == nullptr) {
    // A frame with nothing to draw into is not a frame that has not arrived yet, and retrying
    // would not produce one.
    return GpuError{GpuErrorType::InvalidState,
                    "acquireCurrentTexture: the layer handed out a frame with no texture"};
  }

  // The runtime describes this frame to every later range check using the configured extent, so
  // a layer whose drawable extent moved behind the configuration must not yield a frame that is
  // a different size from the one the runtime is about to claim it is.
  const NS::UInteger width = texture->width();
  const NS::UInteger height = texture->height();
  if (width != configuration_->size.width || height != configuration_->size.height) {
    return GpuError{
        GpuErrorType::InvalidState,
        std::format("acquireCurrentTexture: the layer handed out a {}x{} frame under a {}x{} "
                    "configuration",
                    static_cast<uint64_t>(width), static_cast<uint64_t>(height),
                    configuration_->size.width, configuration_->size.height)};
  }

  drawable_ = NS::RetainPtr(drawable);
  return status;
}

MTL::Texture* MetalSurface::currentTexture() const {
  return drawable_ ? drawable_->texture() : nullptr;
}

Result<SurfaceStatus> MetalSurface::present() {
  if (!drawable_) {
    return GpuError{GpuErrorType::InvalidState, "presentSurface: no frame is being held"};
  }

  // The layer owns the frame from here, matching the runtime's rule that presenting ends the
  // frame whatever it reports.
  const NS::SharedPtr<CA::MetalDrawable> drawable = std::move(drawable_);
  drawable->present();

  return layer_->device() == device_.get() ? SurfaceStatus::Success : SurfaceStatus::Lost;
}

void MetalSurface::abandon() {
  // Releasing the drawable is what returns it: a layer reclaims a frame that was never shown as
  // soon as nothing holds it. That makes the release have to be the last one, so no caller may
  // hold this surface's frames alive in an autorelease pool it has not drained; the runtime
  // hands the drawable to nobody, which is what keeps that true here.
  drawable_.reset();
}

bool MetalSurface::hasOutgrownItsConfiguration() const {
  const CGSize bounds = CoreAnimation::Bounds(layer_.get()).size;
  if (bounds.width <= 0.0 || bounds.height <= 0.0) {
    // An empty bounds rectangle means the layer is not laid out in a window: its drawable extent
    // is the whole of its geometry, so there is nothing for the configuration to have drifted
    // from.
    return false;
  }

  const CGFloat scale = CoreAnimation::ContentsScale(layer_.get());
  const double width = std::round(static_cast<double>(bounds.width) * static_cast<double>(scale));
  const double height = std::round(static_cast<double>(bounds.height) * static_cast<double>(scale));
  return width != static_cast<double>(configuration_->size.width) ||
         height != static_cast<double>(configuration_->size.height);
}

}  // namespace donner::gpu::metal
