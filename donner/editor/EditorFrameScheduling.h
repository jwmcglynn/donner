#pragma once
/// @file

#include <cstddef>
#include <utility>

namespace donner::editor::internal {

/// High-level action for a buffered canvas click before the idle-only hit-test path.
enum class PendingClickBusyAction {
  RunIdleClickPath,
  CompleteFastRedrag,
  CancelBusyRender,
};

/// High-level action for a buffered click once the renderer is idle.
enum class PendingClickIdleAction {
  DispatchSlowPath,
  BeginMarquee,
  WaitForMarqueeIntent,
};

/// End-of-frame action for a deferred document render.
enum class DeferredRenderAction {
  ClearRequest,
  WakeForPenDrag,
  SubmitRender,
  WaitForRendererCompletion,
};

/// Refresh sidebar captures when rendering and interaction are idle and previews may run.
/// @param rendererBusy Whether the renderer owns the document.
/// @param interactionActive Whether an interaction is in progress.
/// @param previewsPaused Whether animation playback or its reset suspends auxiliary work.
[[nodiscard]] bool ShouldRefreshSidebarSnapshots(bool rendererBusy, bool interactionActive,
                                                 bool previewsPaused) noexcept;

/// Report whether deferred thumbnails require another snapshot refresh.
/// @param deferredThumbnailCount Number of thumbnails left pending by this pass.
[[nodiscard]] bool SidebarSnapshotRefreshPendingAfterPass(
    std::size_t deferredThumbnailCount) noexcept;

/// Resolve a document-derived UI boolean without ever entering the live document while the
/// renderer owns it. Busy frames replay the value from the last complete UI epoch.
/// @param rendererBusy Whether the renderer owns the document.
/// @param cachedValue Last value obtained from the idle document.
/// @param resolveWhenIdle Callable that reads the live document.
template <typename Resolver>
[[nodiscard]] bool ResolveCachedDocumentBoolForFrame(bool rendererBusy, bool cachedValue,
                                                     Resolver&& resolveWhenIdle) {
  if (rendererBusy) {
    return cachedValue;
  }
  return static_cast<bool>(std::forward<Resolver>(resolveWhenIdle)());
}

/// Request another frame when the picker dismisses, opens a file, or creates a document.
/// @param dismiss Whether the picker was dismissed.
/// @param openFile Whether file opening was requested.
/// @param newDocument Whether a new document was requested.
[[nodiscard]] bool SamplePickerActionsNeedFollowupFrame(bool dismiss, bool openFile,
                                                        bool newDocument) noexcept;

/// Background carousel work yields while a selected sample owns the next document render.
/// @param showSamplePicker Whether the sample picker is visible.
/// @param samplePresentationPending Whether the selected sample awaits its first frame.
[[nodiscard]] bool ShouldAdvanceSampleThumbnails(bool showSamplePicker,
                                                 bool samplePresentationPending) noexcept;

/// Choose how to advance a deferred render request from the current document and worker state.
/// @param hasDocument Whether a document is loaded.
/// @param penDragFlushed Whether this pass applied a pending pen drag.
/// @param rendererBusy Whether a busy worker or an unpolled result will wake the host.
[[nodiscard]] DeferredRenderAction DeferredRenderActionForState(bool hasDocument,
                                                                bool penDragFlushed,
                                                                bool rendererBusy) noexcept;

/// Prefer cached redrag, then dispatch when document writes are available.
/// @param tookFastRedrag Whether the cached presentation accepted a fast redrag.
/// @param documentWriteUnavailable Whether live document mutation is unavailable.
[[nodiscard]] PendingClickBusyAction PendingClickBusyActionForState(bool tookFastRedrag,
                                                                    bool documentWriteUnavailable);

/// Choose the buffered-click action after the renderer releases the document.
/// @param leftMouseDown Whether the initiating mouse button remains held.
/// @param pendingClickCanStartMarquee Whether the buffered click may start a marquee.
/// @param selectHoldElapsed Whether the selection hold interval elapsed.
/// @param selectDragIntent Whether pointer movement establishes a selection drag.
[[nodiscard]] PendingClickIdleAction PendingClickIdleActionForState(
    bool leftMouseDown, bool pendingClickCanStartMarquee, bool selectHoldElapsed,
    bool selectDragIntent);

}  // namespace donner::editor::internal
