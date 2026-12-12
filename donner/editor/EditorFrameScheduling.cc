#include "donner/editor/EditorFrameScheduling.h"

namespace donner::editor::internal {

bool ShouldRefreshSidebarSnapshots(bool rendererBusy, bool interactionActive,
                                   bool previewsPaused) noexcept {
  return !rendererBusy && !interactionActive && !previewsPaused;
}

bool SidebarSnapshotRefreshPendingAfterPass(std::size_t deferredThumbnailCount) noexcept {
  return deferredThumbnailCount > 0u;
}

bool SamplePickerActionsNeedFollowupFrame(bool dismiss, bool openFile, bool newDocument) noexcept {
  return dismiss || openFile || newDocument;
}

bool ShouldAdvanceSampleThumbnails(bool showSamplePicker, bool samplePresentationPending) noexcept {
  return showSamplePicker && !samplePresentationPending;
}

DeferredRenderAction DeferredRenderActionForState(bool hasDocument, bool penDragFlushed,
                                                  bool rendererBusy) noexcept {
  if (!hasDocument) {
    return DeferredRenderAction::ClearRequest;
  }
  if (penDragFlushed) {
    return DeferredRenderAction::WakeForPenDrag;
  }
  if (!rendererBusy) {
    return DeferredRenderAction::SubmitRender;
  }
  return DeferredRenderAction::WaitForRendererCompletion;
}

PendingClickBusyAction PendingClickBusyActionForState(bool tookFastRedrag,
                                                      bool documentWriteUnavailable) {
  if (tookFastRedrag) {
    return PendingClickBusyAction::CompleteFastRedrag;
  }

  if (documentWriteUnavailable) {
    return PendingClickBusyAction::CancelBusyRender;
  }

  return PendingClickBusyAction::RunIdleClickPath;
}

PendingClickIdleAction PendingClickIdleActionForState(bool leftMouseDown,
                                                      bool pendingClickCanStartMarquee,
                                                      bool selectHoldElapsed,
                                                      bool selectDragIntent) {
  if (!pendingClickCanStartMarquee || !leftMouseDown) {
    return PendingClickIdleAction::DispatchSlowPath;
  }

  if (selectHoldElapsed || selectDragIntent) {
    return PendingClickIdleAction::BeginMarquee;
  }

  return PendingClickIdleAction::WaitForMarqueeIntent;
}

}  // namespace donner::editor::internal
