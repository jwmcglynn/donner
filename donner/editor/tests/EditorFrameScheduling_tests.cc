#include "donner/editor/EditorFrameScheduling.h"

#include <gtest/gtest.h>

namespace donner::editor {

namespace {

TEST(EditorShellInternalTest, SidebarSnapshotRefreshYieldsToInteractionAndRenderRequests) {
  EXPECT_TRUE(internal::ShouldRefreshSidebarSnapshots(
      /*rendererBusy=*/false, /*interactionActive=*/false, /*previewsPaused=*/false));
  EXPECT_FALSE(internal::ShouldRefreshSidebarSnapshots(
      /*rendererBusy=*/false, /*interactionActive=*/false, /*previewsPaused=*/true));
  EXPECT_FALSE(internal::ShouldRefreshSidebarSnapshots(
      /*rendererBusy=*/true, /*interactionActive=*/false, /*previewsPaused=*/false));
  EXPECT_FALSE(internal::ShouldRefreshSidebarSnapshots(
      /*rendererBusy=*/false, /*interactionActive=*/true, /*previewsPaused=*/false));
  EXPECT_FALSE(internal::ShouldRefreshSidebarSnapshots(
      /*rendererBusy=*/true, /*interactionActive=*/true, /*previewsPaused=*/false));
}

TEST(EditorShellInternalTest, DeferredLayerThumbnailsRetainSidebarRefreshObligation) {
  EXPECT_FALSE(internal::SidebarSnapshotRefreshPendingAfterPass(/*deferredThumbnailCount=*/0u));
  EXPECT_TRUE(internal::SidebarSnapshotRefreshPendingAfterPass(/*deferredThumbnailCount=*/3u))
      << "deferred nested thumbnails need a durable refresh obligation, not a one-shot wake";
}

TEST(EditorShellInternalTest, BusyFrameReplaysDocumentUiBooleansWithoutEvaluatingLiveResolver) {
  bool resolverCalled = false;
  EXPECT_TRUE(internal::ResolveCachedDocumentBoolForFrame(
      /*rendererBusy=*/true, /*cachedValue=*/true, [&] {
        resolverCalled = true;
        return false;
      }));
  EXPECT_FALSE(resolverCalled)
      << "A busy UI frame must not enter document traversal just to refresh menu state.";

  EXPECT_FALSE(internal::ResolveCachedDocumentBoolForFrame(
      /*rendererBusy=*/false, /*cachedValue=*/true, [&] {
        resolverCalled = true;
        return false;
      }));
  EXPECT_TRUE(resolverCalled);
}

TEST(EditorShellInternalTest, LateSamplePickerActionsRequestAHostFollowupFrame) {
  EXPECT_FALSE(internal::SamplePickerActionsNeedFollowupFrame(/*dismiss=*/false,
                                                              /*openFile=*/false,
                                                              /*newDocument=*/false));
  EXPECT_TRUE(internal::SamplePickerActionsNeedFollowupFrame(/*dismiss=*/true,
                                                             /*openFile=*/false,
                                                             /*newDocument=*/false));
  EXPECT_TRUE(internal::SamplePickerActionsNeedFollowupFrame(/*dismiss=*/false,
                                                             /*openFile=*/true,
                                                             /*newDocument=*/false));
  EXPECT_TRUE(internal::SamplePickerActionsNeedFollowupFrame(/*dismiss=*/false,
                                                             /*openFile=*/false,
                                                             /*newDocument=*/true));
}

TEST(EditorShellInternalTest, PendingSamplePresentationOwnsTheRenderWorker) {
  EXPECT_FALSE(internal::ShouldAdvanceSampleThumbnails(/*showSamplePicker=*/false,
                                                       /*samplePresentationPending=*/false));
  EXPECT_TRUE(internal::ShouldAdvanceSampleThumbnails(/*showSamplePicker=*/true,
                                                      /*samplePresentationPending=*/false));
  EXPECT_FALSE(internal::ShouldAdvanceSampleThumbnails(/*showSamplePicker=*/true,
                                                       /*samplePresentationPending=*/true))
      << "A selected sample's first document render must not race a carousel thumbnail.";
}

TEST(EditorShellInternalTest, DeferredRenderClearsWithoutADocumentAndSubmitsWhenIdle) {
  EXPECT_EQ(internal::DeferredRenderActionForState(
                /*hasDocument=*/false, /*penDragFlushed=*/true, /*rendererBusy=*/true),
            internal::DeferredRenderAction::ClearRequest);
  EXPECT_EQ(internal::DeferredRenderActionForState(
                /*hasDocument=*/true, /*penDragFlushed=*/false, /*rendererBusy=*/false),
            internal::DeferredRenderAction::SubmitRender);
}

TEST(EditorShellInternalTest, BusyDeferredRenderWaitsForWorkerCompletionInsteadOfSpinning) {
  EXPECT_EQ(internal::DeferredRenderActionForState(
                /*hasDocument=*/true, /*penDragFlushed=*/false, /*rendererBusy=*/true),
            internal::DeferredRenderAction::WaitForRendererCompletion);
  EXPECT_EQ(internal::DeferredRenderActionForState(
                /*hasDocument=*/true, /*penDragFlushed=*/true, /*rendererBusy=*/true),
            internal::DeferredRenderAction::WakeForPenDrag);
}

TEST(EditorShellInternalTest, PendingClickBusyActionPrefersFastRedragThenCancelsBusyRender) {
  EXPECT_EQ(internal::PendingClickBusyActionForState(/*tookFastRedrag=*/true,
                                                     /*documentWriteUnavailable=*/true),
            internal::PendingClickBusyAction::CompleteFastRedrag);
  EXPECT_EQ(internal::PendingClickBusyActionForState(/*tookFastRedrag=*/true,
                                                     /*documentWriteUnavailable=*/false),
            internal::PendingClickBusyAction::CompleteFastRedrag);

  EXPECT_EQ(internal::PendingClickBusyActionForState(/*tookFastRedrag=*/false,
                                                     /*documentWriteUnavailable=*/true),
            internal::PendingClickBusyAction::CancelBusyRender);
  EXPECT_EQ(internal::PendingClickBusyActionForState(/*tookFastRedrag=*/false,
                                                     /*documentWriteUnavailable=*/false),
            internal::PendingClickBusyAction::RunIdleClickPath);
}

TEST(EditorShellInternalTest, PendingClickIdleActionWaitsForMarqueeIntentBeforeSlowPath) {
  EXPECT_EQ(internal::PendingClickIdleActionForState(
                /*leftMouseDown=*/true, /*pendingClickCanStartMarquee=*/true,
                /*selectHoldElapsed=*/true, /*selectDragIntent=*/false),
            internal::PendingClickIdleAction::BeginMarquee);
  EXPECT_EQ(internal::PendingClickIdleActionForState(
                /*leftMouseDown=*/true, /*pendingClickCanStartMarquee=*/true,
                /*selectHoldElapsed=*/false, /*selectDragIntent=*/true),
            internal::PendingClickIdleAction::BeginMarquee);

  EXPECT_EQ(internal::PendingClickIdleActionForState(
                /*leftMouseDown=*/true, /*pendingClickCanStartMarquee=*/true,
                /*selectHoldElapsed=*/false, /*selectDragIntent=*/false),
            internal::PendingClickIdleAction::WaitForMarqueeIntent);

  EXPECT_EQ(internal::PendingClickIdleActionForState(
                /*leftMouseDown=*/false, /*pendingClickCanStartMarquee=*/true,
                /*selectHoldElapsed=*/true, /*selectDragIntent=*/true),
            internal::PendingClickIdleAction::DispatchSlowPath);
  EXPECT_EQ(internal::PendingClickIdleActionForState(
                /*leftMouseDown=*/true, /*pendingClickCanStartMarquee=*/false,
                /*selectHoldElapsed=*/true, /*selectDragIntent=*/true),
            internal::PendingClickIdleAction::DispatchSlowPath);
}

}  // namespace

}  // namespace donner::editor
