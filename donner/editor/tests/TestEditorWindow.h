#pragma once
/// @file
///
/// An editor window whose GPU waits give up on a hang, not on a slow host.

#include <utility>

#include "donner/editor/gui/EditorWindow.h"

#ifdef DONNER_EDITOR_WGPU
#include "donner/svg/renderer/geode/tests/SharedGeodeTestDevice.h"
#endif

namespace donner::editor::tests {

/**
 * A \ref gui::EditorWindow for tests that render real work.
 *
 * An editor window declares its device lost once the GPU makes no progress for the production
 * bound of a few seconds. A test host that shares its GPU with many other tests can pass that
 * while the work is only waiting its turn, and every later frame of the case then comes back
 * empty. This window derives its bounds from the test timeout instead, so a hang still fails the
 * case before the watchdog does.
 *
 * One production bound still applies, because no test can change it: a UI frame that is drawn but
 * not read back declares the device lost once it is 5 seconds old and the GPU has made no progress
 * for as long (`PresentationSubmissionQueue::kCompletionDeadline`). No CI failure from it is known.
 *
 * Tests of the production bounds construct a \ref gui::EditorWindow.
 */
class TestEditorWindow final : public gui::EditorWindow {
public:
  /// Creates the window and sets the test bounds on its devices and its framebuffer readback.
  /// @param options Window options, as for \ref gui::EditorWindow.
  explicit TestEditorWindow(gui::EditorWindowOptions options = {})
      : gui::EditorWindow(std::move(options)) {
#ifdef DONNER_EDITOR_WGPU
    for (const auto& device : {geodeDevice(), geodeFramebufferDevice()}) {
      if (device != nullptr) {
        geode::ConfigureTestGeodeDeviceBudgets(*device);
      }
    }
    setFramebufferReadbackBudgetForTesting(geode::TestFrameStallBound());
#endif
  }
};

}  // namespace donner::editor::tests
