#include "donner/editor/SerialRenderer.h"

#include <utility>

namespace donner::editor {

svg::Renderer CreateSerialRenderer() {
  return svg::Renderer(svg::RendererOptions{.threading = svg::RendererThreading::Serial});
}

svg::Renderer CreateSerialRenderer(std::shared_ptr<geode::GeodeDevice> device) {
  return svg::Renderer(svg::RendererOptions{.geodeDevice = std::move(device),
                                            .threading = svg::RendererThreading::Serial});
}

}  // namespace donner::editor
