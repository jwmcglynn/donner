#include <memory>

#include "donner/svg/renderer/RendererInternal.h"
#include "donner/svg/renderer/RendererTinySkia.h"

namespace donner::svg {

std::unique_ptr<RendererInterface> CreateRendererImplementation(const RendererOptions& options) {
  // The tiny-skia backend is CPU-only; a provided GPU device is ignored.
  return std::make_unique<RendererTinySkia>(options.verbose);
}

}  // namespace donner::svg
