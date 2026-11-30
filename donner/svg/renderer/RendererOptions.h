#pragma once
/// @file

#include <cstdint>
#include <memory>
#include <optional>

#include "donner/base/ThreadingConfig.h"
#include "donner/base/Utils.h"
#include "donner/svg/components/style/StylePassScheduler.h"

namespace donner::geode {
class GeodeDevice;
}

namespace donner::tasks {
class TaskScheduler;
}

namespace donner::svg {

/// Whether a renderer may spread its preparation work over a task scheduler.
enum class RendererThreading : std::uint8_t {
  /// Use \ref RendererOptions::scheduler, or `tasks::DefaultTaskScheduler()` when it is null.
  Scheduled,
  /// Run all work on the calling thread. No scheduler is used, and the default scheduler is not
  /// created. \ref RendererOptions::scheduler must be null.
  Serial,
};

/**
 * Options for constructing a \ref Renderer.
 *
 * The public renderer defaults to the default scheduler; a backend constructed directly uses only
 * the scheduler it is given (`RendererTinySkia` accepts \ref RendererOptions and prepares serially
 * when given no scheduler; `RendererGeode` constructed directly prepares serially). With
 * \ref Renderer:
 * ```cpp
 * Renderer renderer;                                                     // Default scheduler.
 * Renderer scheduled(RendererOptions{.scheduler = &myScheduler});       // A caller's scheduler.
 * Renderer serial(RendererOptions{.threading = RendererThreading::Serial});  // Calling thread.
 * ```
 *
 * The output is identical in every mode. With threading compiled out (the build setting
 * `//donner/base:threading=false`, or WebAssembly without pthreads) every option is accepted and
 * rendering is serial.
 */
struct RendererOptions {
  /// Enable verbose rendering diagnostics.
  bool verbose = false;

  /// Geode device, used when the Geode backend is selected; the tiny-skia backend ignores it.
  /// - Empty (the default): the renderer leases a pooled headless device of its own.
  /// - A device: the renderer shares it, and the caller keeps it alive for every frame.
  /// - A null pointer: the renderer has no device, and draw calls do nothing.
  std::optional<std::shared_ptr<geode::GeodeDevice>> geodeDevice;

  /// Scheduler for frame preparation, borrowed: it must outlive the renderer. When it is null,
  /// \ref Renderer uses `tasks::DefaultTaskScheduler()` unless \ref threading is
  /// \ref RendererThreading::Serial, and a backend constructed directly prepares serially.
  /// Its other tasks must leave capacity for frame preparation without waiting on the drawing
  /// thread or acquiring its document guard. Drawing on a worker of this scheduler prepares
  /// serially.
  tasks::TaskScheduler* scheduler = nullptr;

  /// Whether to use a scheduler at all. \ref RendererThreading::Serial with a non-null
  /// \ref scheduler fails a release assertion.
  RendererThreading threading = RendererThreading::Scheduled;
};

/**
 * The preparation scheduler that \p options name: \ref RendererOptions::scheduler, or none when it
 * is null, for \ref RendererThreading::Serial, or with threading compiled out. It is never the
 * default scheduler: a backend constructed directly uses only the scheduler it is given, while
 * \ref Renderer falls back to the default scheduler for a null one.
 *
 * Always inlined, so a caller whose options name no scheduler does not link the scheduled style
 * pass.
 */
[[nodiscard, gnu::always_inline]] inline StylePassScheduler GivenPreparationScheduler(
    const RendererOptions& options) {
  UTILS_RELEASE_ASSERT_MSG(
      options.threading != RendererThreading::Serial || options.scheduler == nullptr,
      "RendererThreading::Serial takes no scheduler");
#if DONNER_THREADING_ENABLED
  if (options.scheduler != nullptr) {
    return options.scheduler;
  }
#endif
  // With threading compiled out every scheduler runs inline, so prepare serially.
  return {};
}

}  // namespace donner::svg
