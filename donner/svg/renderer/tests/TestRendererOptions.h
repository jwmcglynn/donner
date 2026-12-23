#pragma once
/// @file
/// \c donner::svg::test::TestRendererOptions - options for a \ref donner::svg::Renderer whose GPU
/// waits give up on a hang, not on a slow host.

#include "donner/svg/renderer/RendererOptions.h"

namespace donner::svg::test {

/**
 * Options for a renderer that a test draws with.
 *
 * A Geode renderer that is given no device leases one from a pool that waits only as long as
 * production does, so on a busy host the first snapshot of a test can run out of time and come back
 * empty. These options lease a device from a pool of the same kind whose waits are bounded by the
 * test timeout. As in production, each live renderer has a device to itself, and a renderer reuses
 * the device of one that is gone.
 *
 * ```cpp
 * Renderer renderer(TestRendererOptions());
 * ```
 *
 * Without the Geode backend, and for options that already name a device, returns \p options as is.
 *
 * @param options Options to add the device to.
 */
[[nodiscard]] RendererOptions TestRendererOptions(RendererOptions options = {});

}  // namespace donner::svg::test
