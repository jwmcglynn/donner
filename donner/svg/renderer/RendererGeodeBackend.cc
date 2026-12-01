#include <memory>

#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/RendererInternal.h"

namespace donner::svg {

std::unique_ptr<RendererInterface> CreateRendererImplementation(const RendererOptions& options) {
  if (options.geodeDevice) {
    return std::make_unique<RendererGeode>(*options.geodeDevice, options.verbose);
  }
  return std::make_unique<RendererGeode>(options.verbose);
}

}  // namespace donner::svg
