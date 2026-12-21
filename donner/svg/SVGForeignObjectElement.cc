#include "donner/svg/SVGForeignObjectElement.h"

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "donner/svg/SVGDocument.h"
#include "donner/svg/SizedElementAttributes.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/resources/RenderTargetComponent.h"
#include "donner/svg/renderer/PixelFormatUtils.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {
namespace {

using components::RenderTargetComponent;
using components::RenderTargetCounters;
using components::RenderTargetFrame;
using components::SizedElementProperties;

void InvalidateGeometry(EntityHandle handle) {
  components::LayoutSystem().invalidate(handle);
  components::RenderingContext(*handle.registry()).invalidateRenderTree();
}

/// Record that \p handle draws different content, without touching any style or layout input.
void MarkContentFrameChanged(EntityHandle handle) {
  handle.get_or_emplace<components::DirtyFlagsComponent>().mark(
      components::DirtyFlagsComponent::ContentFrame);
}

/// Whether \p size is positive and within the image decode limit on both sides.
bool IsValidFrameSize(Vector2i size) {
  return size.x > 0 && size.y > 0 && size.x <= kMaxImageDimension && size.y <= kMaxImageDimension;
}

/// Whether \p bitmap has a valid size, and rows that cover its width and fit its pixel buffer.
bool IsValidBitmap(const RendererBitmap& bitmap) {
  if (!IsValidFrameSize(bitmap.dimensions)) {
    return false;
  }
  const std::size_t tightRowBytes = static_cast<std::size_t>(bitmap.dimensions.x) * 4u;
  const std::size_t rowGaps = static_cast<std::size_t>(bitmap.dimensions.y) - 1u;
  // The last row needs only its own pixels; every earlier row is a full stride. Dividing instead
  // of multiplying keeps a huge stride from overflowing.
  return bitmap.rowBytes >= tightRowBytes && bitmap.pixels.size() >= tightRowBytes &&
         (rowGaps == 0 || bitmap.rowBytes <= (bitmap.pixels.size() - tightRowBytes) / rowGaps);
}

/// Tightly packed straight-alpha pixels of a valid \p bitmap, reusing its buffer when it already
/// has that form.
std::vector<std::uint8_t> StraightAlphaPixels(RendererBitmap bitmap) {
  const int width = bitmap.dimensions.x;
  const int height = bitmap.dimensions.y;
  if (bitmap.alphaType == AlphaType::Premultiplied) {
    return UnpremultiplyRgbaRows(bitmap.pixels, width, height, bitmap.rowBytes);
  }
  const std::size_t tightRowBytes = static_cast<std::size_t>(width) * 4u;
  if (bitmap.rowBytes != tightRowBytes) {
    return CopyTightRgbaRows(bitmap.pixels, width, height, bitmap.rowBytes);
  }
  bitmap.pixels.resize(tightRowBytes * static_cast<std::size_t>(height));
  return std::move(bitmap.pixels);
}

/**
 * The frame to bind for \p image, or null when it is invalid or the document's decoded-image
 * budget refuses its pixels. Refusals are counted in \p counters.
 *
 * @param registry Document registry, for its resource family budget.
 * @param image Non-empty image to bind.
 * @param counters Counters to record a refusal in.
 */
std::shared_ptr<const RenderTargetFrame> MakeFrame(Registry& registry, RendererImage image,
                                                   RenderTargetCounters& counters) {
  auto frame = std::make_shared<RenderTargetFrame>();
  if (image.textureSnapshot() != nullptr) {
    frame->texture = image.textureSnapshot();
    if (!IsValidFrameSize(frame->texture->dimensions())) {
      ++counters.invalidFrames;
      return nullptr;
    }
    return frame;
  }

  RendererBitmap bitmap = std::move(image).releaseBitmap();
  if (!IsValidBitmap(bitmap)) {
    ++counters.invalidFrames;
    return nullptr;
  }
  const Vector2i size = bitmap.dimensions;
  const std::size_t bytes =
      static_cast<std::size_t>(size.x) * static_cast<std::size_t>(size.y) * 4u;
  const auto* family = registry.ctx().find<components::DocumentResourceFamilyContext>();
  // A plain reservation latches the family budget on a refusal, which would refuse every later
  // image and frame. Documents that share the family can reserve from other threads, so the check
  // and the charge must be one step.
  frame->reservation = components::DecodedImageReservation::TryCreate(
      family != nullptr ? family->budget : nullptr, bytes);
  if (frame->reservation == nullptr) {
    ++counters.budgetRefusals;
    return nullptr;
  }
  frame->pixels = ImageResource{StraightAlphaPixels(std::move(bitmap)), size.x, size.y};
  return frame;
}

}  // namespace

SVGForeignObjectElement SVGForeignObjectElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  // Foreign content is kept in the document tree but never rendered.
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::NoTraverseChildren);
  handle.emplace<components::SizedElementComponent>();
  return SVGForeignObjectElement(handle);
}

void SVGForeignObjectElement::setX(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::x, value);
  InvalidateGeometry(handle_);
}

void SVGForeignObjectElement::setY(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::y, value);
  InvalidateGeometry(handle_);
}

void SVGForeignObjectElement::setWidth(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::width, value);
  InvalidateGeometry(handle_);
}

void SVGForeignObjectElement::setHeight(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::height,
                                 value);
  InvalidateGeometry(handle_);
}

Lengthd SVGForeignObjectElement::x() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::x).value();
}

Lengthd SVGForeignObjectElement::y() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::y).value();
}

std::optional<Lengthd> SVGForeignObjectElement::width() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::width);
}

std::optional<Lengthd> SVGForeignObjectElement::height() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::height);
}

Lengthd SVGForeignObjectElement::computedX() const {
  return details::GetComputedSizedElementLength(handle_, &components::SizedElementProperties::x).value();
}

Lengthd SVGForeignObjectElement::computedY() const {
  return details::GetComputedSizedElementLength(handle_, &components::SizedElementProperties::y).value();
}

std::optional<Lengthd> SVGForeignObjectElement::computedWidth() const {
  return details::GetComputedSizedElementLength(handle_, &components::SizedElementProperties::width);
}

std::optional<Lengthd> SVGForeignObjectElement::computedHeight() const {
  return details::GetComputedSizedElementLength(handle_, &components::SizedElementProperties::height);
}

bool SVGForeignObjectElement::setRenderTarget(RendererImage frame) {
  if (frame.empty()) {
    clearRenderTarget();
    return true;
  }

  DocumentMutationBatch mutation = handle_.mutationBatch();
  EntityHandle handle = handle_;
  // Emplacing returns the document's counters when they already exist.
  RenderTargetCounters& counters = handle.registry()->ctx().emplace<RenderTargetCounters>();
  std::shared_ptr<const RenderTargetFrame> bound =
      MakeFrame(*handle.registry(), std::move(frame), counters);
  if (bound == nullptr) {
    mutation.cancel();
    return false;
  }
  handle_.emplace_or_replace<RenderTargetComponent>(mutation.access(), std::move(bound));
  MarkContentFrameChanged(handle);
  ++counters.boundFrames;
  return true;
}

void SVGForeignObjectElement::clearRenderTarget() {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  if (!handle_.all_of<RenderTargetComponent>()) {
    mutation.cancel();
    return;
  }
  handle_.remove<RenderTargetComponent>(mutation.access());
  MarkContentFrameChanged(handle_);
}

bool SVGForeignObjectElement::hasRenderTarget() const {
  return handle_.all_of<RenderTargetComponent>();
}

}  // namespace donner::svg
