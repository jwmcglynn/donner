#pragma once
/// @file

#include <memory>

#include "donner/svg/renderer/Renderer.h"

namespace donner::geode {
class GeodeDevice;
}

namespace donner::editor {

/**
 * Creates one of the editor's renderers. The editor starts no task scheduler, so its renderers
 * prepare serially (`svg::RendererThreading::Serial`) and never create the default scheduler.
 * The options are built here, once, rather than at each call site, which keeps their code out of
 * the callers.
 *
 * @return A renderer that leases a headless Geode device when the Geode backend is selected.
 */
svg::Renderer CreateSerialRenderer();

/**
 * Creates one of the editor's serial renderers on \p device, as \ref CreateSerialRenderer().
 *
 * @param device Geode device to share. A null device gives a renderer that draws nothing.
 */
svg::Renderer CreateSerialRenderer(std::shared_ptr<geode::GeodeDevice> device);

}  // namespace donner::editor
