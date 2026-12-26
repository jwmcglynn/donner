/// @file
/// Vulkan buffer/texture transfers, command submission, host buffer mapping, and presentation
/// hooks for \c donner::gpu::vulkan::VulkanDevice.

#include "donner/gpu/vulkan/VulkanDeviceInternal.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/Utils.h"
#include "donner/gpu/BufferMappingTable.h"
#include "donner/gpu/vulkan/VulkanBufferAllocator.h"
#include "donner/gpu/vulkan/VulkanQueueProgress.h"
#include "donner/gpu/vulkan/VulkanResourceState.h"
#include "donner/gpu/vulkan/VulkanSwapchain.h"

namespace donner::gpu::vulkan {

Status VulkanDevice::onWriteBuffer(uint32_t slotIndex, uint64_t offsetBytes,
                                   std::span<const uint8_t> data) {
  DONNER_VULKAN_DEVICE_ENTRY();
  const Impl::BufferRecord* record = internal::FindRecord(impl_->buffers, slotIndex);
  if (record == nullptr || record->allocation.mapped == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("buffer slot {} has no Vulkan buffer", slotIndex)};
  }
  if (data.empty()) {
    return OkStatus();
  }
  const uint64_t lastUse = std::max(bufferLastUseSerial(slotIndex), record->uploadSerial);
  const uint64_t completed = completedSerial();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, lastErrorForTest()};
  }
  if (lastUse > completed || impl_->hasPendingBufferWrite(slotIndex)) {
    if (offsetBytes % 4 == 0 && data.size() % 4 == 0) {
      return impl_->queueBufferWrite(slotIndex, offsetBytes, data);
    }
    if (Status status = waitForBufferAccess(lastUse, "writeBuffer"); status.hasError()) {
      return status;
    }
    impl_->flushPendingBufferWritesToHost(slotIndex, record->allocation.mapped);
  }
  std::memcpy(static_cast<uint8_t*>(record->allocation.mapped) + offsetBytes, data.data(),
              data.size());
  return OkStatus();
}

Status VulkanDevice::Impl::encodePendingBufferWrites(EncodingState& state) {
  if (pendingBufferWrites.empty()) {
    return OkStatus();
  }
  auto staging = createHostVisibleBuffer(pendingBufferWriteBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                         "queued buffer writes");
  if (staging.hasError()) {
    return std::move(staging).error();
  }
  state.bufferWriteStaging = std::move(staging).result();
  ++bufferWriteStagingAllocations;

  VkMemoryBarrier hostBarrier = {};
  hostBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  hostBarrier.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
  hostBarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  api->vkCmdPipelineBarrier(state.commandBuffer, VK_PIPELINE_STAGE_HOST_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &hostBarrier, 0, nullptr, 0,
                            nullptr);
  VkDeviceSize stagingOffset = 0;
  for (const PendingBufferWrite& write : pendingBufferWrites) {
    const BufferRecord* destination = internal::FindRecord(buffers, write.slotIndex);
    if (destination == nullptr) {
      return GpuError{GpuErrorType::InvalidState, "queued buffer write lost its destination"};
    }
    std::memcpy(static_cast<uint8_t*>(state.bufferWriteStaging.allocation.mapped) + stagingOffset,
                write.bytes.data(), write.bytes.size());
    VkBufferMemoryBarrier beforeCopy = {};
    beforeCopy.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    beforeCopy.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    beforeCopy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    beforeCopy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    beforeCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    beforeCopy.buffer = destination->buffer;
    beforeCopy.offset = write.offsetBytes;
    beforeCopy.size = write.bytes.size();
    api->vkCmdPipelineBarrier(state.commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &beforeCopy, 0,
                              nullptr);
    const VkBufferCopy copy{stagingOffset, write.offsetBytes, write.bytes.size()};
    api->vkCmdCopyBuffer(state.commandBuffer, state.bufferWriteStaging.buffer, destination->buffer,
                         1, &copy);
    stagingOffset += write.bytes.size();
  }
  VkMemoryBarrier afterCopies = {};
  afterCopies.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  afterCopies.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  afterCopies.dstAccessMask =
      VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
  api->vkCmdPipelineBarrier(state.commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                            &afterCopies, 0, nullptr, 0, nullptr);
  return OkStatus();
}

void VulkanDevice::Impl::destroyUploadObjects(VkFence fence, VkCommandBuffer commandBuffer,
                                              BufferRecord& staging) {
  if (fence != VK_NULL_HANDLE) {
    api->vkDestroyFence(device, fence, nullptr);
  }
  if (commandBuffer != VK_NULL_HANDLE) {
    api->vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
  }
  destroyBufferRecord(staging);
}

void VulkanDevice::Impl::recordTextureUploadCopy(VkCommandBuffer commandBuffer,
                                                 uint32_t textureSlot, const TextureRecord& texture,
                                                 VkBuffer stagingBuffer,
                                                 const TexelCopyBufferLayout& dataLayout,
                                                 const Extent2d& writeSize,
                                                 const Origin2d& destinationOrigin) {
  transitionTexture(commandBuffer, textureSlot, texture, TextureUsageKind::TransferWrite);

  const uint32_t texelSize = TextureFormatBytesPerTexel(texture.format);
  VkBufferImageCopy copyRegion = {};
  copyRegion.bufferOffset = dataLayout.offsetBytes;
  copyRegion.bufferRowLength = dataLayout.bytesPerRow / texelSize;  // In texels.
  copyRegion.bufferImageHeight = dataLayout.rowsPerImage;
  copyRegion.imageSubresource = VkImageSubresourceLayers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copyRegion.imageOffset = VkOffset3D{static_cast<int32_t>(destinationOrigin.x),
                                      static_cast<int32_t>(destinationOrigin.y), 0};
  copyRegion.imageExtent = VkExtent3D{writeSize.width, writeSize.height, 1};
  api->vkCmdCopyBufferToImage(commandBuffer, stagingBuffer, texture.image,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);

  // Sampled textures move straight to their descriptor layout; others stay transfer-dst until a
  // later encode transitions them.
  if (HasAllFlags(texture.usage, TextureUsage::Sampled)) {
    transitionTexture(commandBuffer, textureSlot, texture, TextureUsageKind::SampledRead);
  }
}

void VulkanDevice::Impl::releaseUploadProgressEvent(VkEvent& progressEvent, bool submitted,
                                                    VulkanQueueRetirement retirement) {
  if (queueProgress == nullptr || progressEvent == VK_NULL_HANDLE) {
    return;
  }
  if (submitted) {
    queueProgress->retire(std::span(&progressEvent, 1), retirement);
  } else {
    queueProgress->releaseUnsubmitted(std::span(&progressEvent, 1));
  }
  progressEvent = VK_NULL_HANDLE;
}

Status VulkanDevice::Impl::recordTextureUploadCommandBuffer(
    VkCommandBuffer commandBuffer, uint32_t textureSlot, const TextureRecord& texture,
    VkBuffer stagingBuffer, const TexelCopyBufferLayout& dataLayout, const Extent2d& writeSize,
    const Origin2d& destinationOrigin, VkEvent& progressEvent) {
  VkCommandBufferBeginInfo beginInfo = {};
  beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (const VkResult result = api->vkBeginCommandBuffer(commandBuffer, &beginInfo);
      result != VK_SUCCESS) {
    return internal::VkError("vkBeginCommandBuffer", result);
  }

  recordTextureUploadCopy(commandBuffer, textureSlot, texture, stagingBuffer, dataLayout, writeSize,
                          destinationOrigin);

  if (queueProgress != nullptr) {
    // Set once the staged copy finishes, so waits behind this upload and sequential upload-fence
    // waits at teardown see the queue advance.
    Result<VkEvent> eventResult = queueProgress->acquire();
    if (eventResult.hasError()) {
      return std::move(eventResult).error();
    }
    progressEvent = eventResult.result();
    api->vkCmdSetEvent(commandBuffer, progressEvent, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  }

  if (const VkResult result = api->vkEndCommandBuffer(commandBuffer); result != VK_SUCCESS) {
    return internal::VkError("vkEndCommandBuffer", result);
  }
  return OkStatus();
}

Status VulkanDevice::Impl::submitAndWaitTextureUpload(VkCommandBuffer commandBuffer, VkFence& fence,
                                                      VkEvent progressEvent,
                                                      bool& objectsStillInUse, bool& reachedQueue) {
  VkFenceCreateInfo fenceInfo = {};
  fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  if (const VkResult result = api->vkCreateFence(device, &fenceInfo, nullptr, &fence);
      result != VK_SUCCESS) {
    return internal::VkError("vkCreateFence", result);
  }

  const std::span<const VkEvent> progressEvents = progressEvent != VK_NULL_HANDLE
                                                      ? std::span<const VkEvent>(&progressEvent, 1)
                                                      : std::span<const VkEvent>{};
  if (const VkResult result = submitToQueue({&commandBuffer, 1}, fence, {}, progressEvents);
      result != VK_SUCCESS) {
    if (!internal::SubmissionWasRejected(result) &&
        !drainAfterDeviceLoss(result, "vkQueueSubmit (writeTexture)")) {
      objectsStillInUse = true;
      executionUncertain = true;
      recordError(std::format("vkQueueSubmit (writeTexture) completion unknown: {}",
                              VkResultToString(result)));
    }
    return internal::VkError("vkQueueSubmit (writeTexture)", result);
  }
  // Past this point the work is the queue's, and it will run whatever this call reports.
  reachedQueue = true;

  if (uploadFailureMode == UploadFailureModeForTest::AfterSubmit) {
    // Test seam: stand in for a wait that times out on a submission the queue has accepted.
    uploadFailureMode.reset();
    objectsStillInUse = true;
    return GpuError{GpuErrorType::InvalidState,
                    "writeTexture: injected post-submit upload timeout"};
  }

  return waitForTextureUpload(fence, objectsStillInUse);
}

Status VulkanDevice::Impl::waitForTextureUpload(VkFence fence, bool& objectsStillInUse) {
  const FenceProgressWait waited =
      waitForFenceWhileQueueProgresses(fence, internal::kUploadStallTimeout);
  if (waited.end == FenceProgressWaitEnd::Signalled) {
    return OkStatus();
  }
  if (waited.end == FenceProgressWaitEnd::Failed && waited.result == VK_ERROR_DEVICE_LOST) {
    recordDeviceLoss("vkWaitForFences (writeTexture) reported device loss");
    return internal::VkError("vkWaitForFences (writeTexture)", waited.result);
  }
  // A wait that did not see the fence signal does not prove completion, whatever ended it, so
  // ownership is retained until polling or teardown does.
  objectsStillInUse = true;
  if (waited.end == FenceProgressWaitEnd::RootLost) {
    // A loss another device over the root declared leaves no error here; it is still a loss.
    if (!hasError()) {
      return GpuError{GpuErrorType::DeviceLost,
                      "writeTexture cannot wait for its upload: the device was lost"};
    }
    return GpuError{GpuErrorType::InvalidState, errorMessage()};
  }
  return internal::VkError("vkWaitForFences (writeTexture, still pending)", waited.result);
}

Status VulkanDevice::Impl::finishTextureUpload(uint32_t slotIndex, VkCommandBuffer commandBuffer,
                                               VkFence& fence, BufferRecord& staging,
                                               VkEvent progressEvent, bool& reachedQueue) {
  const auto cleanup = [&](VulkanQueueRetirement retirement) {
    releaseUploadProgressEvent(progressEvent, reachedQueue, retirement);
    destroyUploadObjects(fence, commandBuffer, staging);
  };
  bool objectsStillInUse = false;
  const Status submitStatus = submitAndWaitTextureUpload(commandBuffer, fence, progressEvent,
                                                         objectsStillInUse, reachedQueue);
  if (submitStatus.hasError()) {
    if (objectsStillInUse) {
      pendingUploads.push_back(
          {fence, commandBuffer, staging, slotIndex, std::nullopt, progressEvent});
    } else {
      cleanup(rootLoss->lost.load(std::memory_order_acquire) ? VulkanQueueRetirement::DeviceLost
                                                             : VulkanQueueRetirement::Completed);
    }
    return submitStatus;
  }

  cleanup(VulkanQueueRetirement::Completed);
  return OkStatus();
}

Status VulkanDevice::onWriteTexture(uint32_t slotIndex, std::span<const uint8_t> data,
                                    const TexelCopyBufferLayout& dataLayout,
                                    const Extent2d& writeSize, const Origin2d& destinationOrigin) {
  DONNER_VULKAN_DEVICE_ENTRY();
  const std::unique_lock executionLock = impl_->lockExecution();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  // A root another device over it declared lost will not run the copy, so its fence would never
  // signal and its objects would stay pending: refuse the upload before staging anything.
  if (isLost()) {
    return GpuError{GpuErrorType::DeviceLost, "writeTexture cannot upload: the device was lost"};
  }
  Impl& impl = *impl_;
  Impl::TextureRecord* texture = internal::FindRecord(impl.textures, slotIndex);
  if (texture == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("texture slot {} has no Vulkan image", slotIndex)};
  }

  // Same conservative alignment rule as copyTextureToBuffer (see onSubmit): keep every
  // buffer-image copy offset 4-byte aligned so uploads stay portable across queue/format
  // combinations. Only sub-4-byte R8 offsets can trip this.
  if (dataLayout.offsetBytes % 4 != 0) {
    return GpuError{GpuErrorType::Unsupported,
                    std::format("writeTexture: offsetBytes {} is not 4-byte aligned; the Vulkan "
                                "backend requires 4-byte-aligned copy offsets",
                                dataLayout.offsetBytes)};
  }

  // Staged upload through a transient host-visible buffer, executed synchronously: the internal
  // submission is fenced and waited on before returning, which both orders the write against
  // every previously submitted use of the image (single in-order queue) and lets the staging
  // buffer be destroyed immediately.
  Result<Impl::BufferRecord> stagingResult = impl.createHostVisibleBuffer(
      data.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, "writeTexture staging");
  if (stagingResult.hasError()) {
    return std::move(stagingResult).error();
  }
  Impl::BufferRecord staging = std::move(stagingResult).result();
  std::memcpy(staging.allocation.mapped, data.data(), data.size());

  // Fail-closed cleanup for every early return below.
  VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkEvent progressEvent = VK_NULL_HANDLE;
  const auto cleanup = [&]() {
    impl.releaseUploadProgressEvent(progressEvent, /*submitted=*/false);
    impl.destroyUploadObjects(fence, commandBuffer, staging);
  };

  Result<VkCommandBuffer> commandBufferResult = impl.allocateCommandBuffer();
  if (commandBufferResult.hasError()) {
    cleanup();
    return std::move(commandBufferResult).error();
  }
  commandBuffer = commandBufferResult.result();

  // Accepted submissions retain their transitions even if the wait fails. Unsubmitted work is
  // discarded. Device loss makes layouts undefined and blocks later use through the error latch.
  struct StagedUploadGuard {
    Impl* impl = nullptr;       //!< Device whose staged state this guards.
    bool reachedQueue = false;  //!< Whether the queue accepted the submission.

    ~StagedUploadGuard() {
      if (reachedQueue) {
        impl->syncStates.commitStaged();
      } else {
        impl->syncStates.discardStaged();
      }
    }
  } stagedUploadGuard{&impl, false};

  if (Status status = impl.recordTextureUploadCommandBuffer(commandBuffer, slotIndex, *texture,
                                                            staging.buffer, dataLayout, writeSize,
                                                            destinationOrigin, progressEvent);
      status.hasError()) {
    cleanup();
    return status;
  }

  if (impl.uploadFailureMode == UploadFailureModeForTest::BeforeSubmit) {
    // Test seam: fail exactly where a real end-of-recording or submit failure would, which is
    // after the transitions have been staged and before anything reaches the queue.
    impl.uploadFailureMode.reset();
    cleanup();
    return GpuError{GpuErrorType::InvalidState, "writeTexture: injected pre-submit failure"};
  }

  return impl.finishTextureUpload(slotIndex, commandBuffer, fence, staging, progressEvent,
                                  stagedUploadGuard.reachedQueue);
}

void VulkanDevice::Impl::transitionTexture(VkCommandBuffer commandBuffer, uint32_t textureSlot,
                                           const TextureRecord& record, TextureUsageKind usage) {
  // Before the early return below: a use that needs no barrier is still a use, and a submission
  // that writes a surface's frame has to carry that frame's acquisition wait either way.
  encodedTextureSlots.push_back(textureSlot);

  const TextureSyncState current = syncStates.stateOf(textureSlot);
  const ImageBarrierParams params = TransitionFor(current, usage);
  const bool wasWritten = current.access != 0 && params.srcAccess != 0;
  if (params.oldLayout == params.newLayout && !wasWritten) {
    return;  // Same layout and nothing to make available: no hazard to order.
  }
  internal::RecordImageBarrier(*api, commandBuffer, record.image, params);
  if (recordedBarriers) {
    recordedBarriers->push_back(RecordedImageBarrierForTest{
        textureSlot, static_cast<uint32_t>(params.srcStage), static_cast<uint32_t>(params.dstStage),
        static_cast<uint32_t>(params.srcAccess), static_cast<uint32_t>(params.dstAccess),
        static_cast<int32_t>(params.oldLayout), static_cast<int32_t>(params.newLayout)});
  }
  syncStates.stage(textureSlot, StateAfterUsage(usage));
}

void VulkanDevice::Impl::destroyTransientEncodingObjects(EncodingState& state) {
  for (VkFramebuffer framebuffer : state.transientFramebuffers) {
    api->vkDestroyFramebuffer(device, framebuffer, nullptr);
  }
  for (VkRenderPass renderPass : state.transientRenderPasses) {
    api->vkDestroyRenderPass(device, renderPass, nullptr);
  }
  // Freeing a command buffer in the recording state is legal; it has not been submitted.
  if (!state.commandBuffers.empty()) {
    api->vkFreeCommandBuffers(device, commandPool,
                              static_cast<uint32_t>(state.commandBuffers.size()),
                              state.commandBuffers.data());
  }
}

void VulkanDevice::Impl::transitionBoundTextures(EncodingState& state,
                                                 const BindGroupRecord& group) {
  const auto transitionTo = [&](uint32_t textureSlot, TextureUsageKind usage) {
    if (const TextureRecord* texture = internal::FindRecord(textures, textureSlot)) {
      transitionTexture(state.commandBuffer, textureSlot, *texture, usage);
    }
  };
  for (const uint32_t sampledSlot : group.sampledTextureSlots) {
    transitionTo(sampledSlot, TextureUsageKind::SampledRead);
  }
  for (const uint32_t storageSlot : group.storageTextureSlots) {
    transitionTo(storageSlot, TextureUsageKind::StorageWrite);
  }
}

void VulkanDevice::Impl::transitionRenderPassBoundTextures(EncodingState& state,
                                                           std::span<const Command> commands,
                                                           size_t beginIndex) {
  for (size_t scanIndex = beginIndex + 1; scanIndex < commands.size(); ++scanIndex) {
    if (std::get_if<EndRenderPassCommand>(&commands[scanIndex]) != nullptr) {
      break;
    }
    const auto* scannedBindGroup = std::get_if<SetBindGroupCommand>(&commands[scanIndex]);
    if (scannedBindGroup == nullptr) {
      continue;
    }
    const BindGroupRecord* scannedGroup =
        internal::FindRecord(bindGroups, scannedBindGroup->bindGroupId.slotIndex);
    if (scannedGroup == nullptr) {
      continue;  // The SetBindGroupCommand handler below fails closed on this.
    }
    transitionBoundTextures(state, *scannedGroup);
  }
}

Status VulkanDevice::Impl::beginEncodedRenderPass(EncodingState& state,
                                                  const BeginRenderPassCommand& beginPass) {
  const std::vector<RenderPassColorAttachment>& attachmentDescriptors =
      beginPass.descriptor.colorAttachments;

  std::vector<VkAttachmentDescription> attachments;
  std::vector<VkAttachmentReference> colorRefs;
  std::vector<VkImageView> attachmentViews;
  std::vector<VkClearValue> clearValues;

  for (size_t i = 0; i < attachmentDescriptors.size(); ++i) {
    const RenderPassColorAttachment& attachment = attachmentDescriptors[i];
    const TextureViewRecord* view = internal::FindRecord(textureViews, attachment.view.slotIndex());
    TextureRecord* texture =
        view != nullptr ? internal::FindRecord(textures, view->textureSlot) : nullptr;
    if (view == nullptr || texture == nullptr) {
      return GpuError{
          GpuErrorType::InvalidState,
          std::format("render pass attachment {} does not resolve to a Vulkan image", i)};
    }
    if (view->view == VK_NULL_HANDLE) {
      return GpuError{GpuErrorType::InvalidState,
                      std::format("render pass attachment {} has no native image view", i)};
    }

    // Explicit transition to the attachment layout; the pass then begins and ends in
    // COLOR_ATTACHMENT_OPTIMAL, so the pass itself performs no layout transition.
    transitionTexture(state.commandBuffer, view->textureSlot, *texture,
                      TextureUsageKind::ColorAttachment);

    VkAttachmentDescription attachmentDescription = {};
    attachmentDescription.format = internal::ToVkFormat(texture->format);
    attachmentDescription.samples = VK_SAMPLE_COUNT_1_BIT;
    attachmentDescription.loadOp = internal::ToVkLoadOp(attachment.loadOp);
    attachmentDescription.storeOp = internal::ToVkStoreOp(attachment.storeOp);
    attachmentDescription.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachmentDescription.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachmentDescription.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachmentDescription.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments.push_back(attachmentDescription);
    colorRefs.push_back(
        VkAttachmentReference{static_cast<uint32_t>(i), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
    attachmentViews.push_back(view->view);

    VkClearValue clearValue = {};
    clearValue.color.float32[0] = static_cast<float>(attachment.clearColor[0]);
    clearValue.color.float32[1] = static_cast<float>(attachment.clearColor[1]);
    clearValue.color.float32[2] = static_cast<float>(attachment.clearColor[2]);
    clearValue.color.float32[3] = static_cast<float>(attachment.clearColor[3]);
    clearValues.push_back(clearValue);

    // All attachments share one extent (base-class beginRenderPass validation), so the
    // last one is authoritative.
    state.passExtent = texture->size;
  }

  VkSubpassDescription subpass = {};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = static_cast<uint32_t>(colorRefs.size());
  subpass.pColorAttachments = colorRefs.data();

  // Per-image barriers provide synchronization without changing pipeline render-pass compatibility.
  VkRenderPassCreateInfo renderPassInfo = {};
  renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  renderPassInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
  renderPassInfo.pAttachments = attachments.data();
  renderPassInfo.subpassCount = 1;
  renderPassInfo.pSubpasses = &subpass;

  VkRenderPass renderPass = VK_NULL_HANDLE;
  if (const VkResult result =
          api->vkCreateRenderPass(device, &renderPassInfo, nullptr, &renderPass);
      result != VK_SUCCESS) {
    return internal::VkError("vkCreateRenderPass", result);
  }
  state.transientRenderPasses.push_back(renderPass);

  VkFramebufferCreateInfo framebufferInfo = {};
  framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
  framebufferInfo.renderPass = renderPass;
  framebufferInfo.attachmentCount = static_cast<uint32_t>(attachmentViews.size());
  framebufferInfo.pAttachments = attachmentViews.data();
  framebufferInfo.width = state.passExtent.width;
  framebufferInfo.height = state.passExtent.height;
  framebufferInfo.layers = 1;
  VkFramebuffer framebuffer = VK_NULL_HANDLE;
  if (const VkResult result =
          api->vkCreateFramebuffer(device, &framebufferInfo, nullptr, &framebuffer);
      result != VK_SUCCESS) {
    return internal::VkError("vkCreateFramebuffer", result);
  }
  state.transientFramebuffers.push_back(framebuffer);

  VkRenderPassBeginInfo passBeginInfo = {};
  passBeginInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
  passBeginInfo.renderPass = renderPass;
  passBeginInfo.framebuffer = framebuffer;
  passBeginInfo.renderArea = VkRect2D{{0, 0}, {state.passExtent.width, state.passExtent.height}};
  passBeginInfo.clearValueCount = static_cast<uint32_t>(clearValues.size());
  passBeginInfo.pClearValues = clearValues.data();
  api->vkCmdBeginRenderPass(state.commandBuffer, &passBeginInfo, VK_SUBPASS_CONTENTS_INLINE);
  state.inRenderPass = true;

  // WebGPU-style pass defaults: full-attachment viewport and scissor. The negative-height
  // viewport (VK_KHR_maintenance1, core in 1.1) flips Vulkan's y-down clip space to match
  // the WebGPU/Metal convention the shared shaders and MVPs assume.
  VkViewport viewport = {};
  viewport.x = 0.0f;
  viewport.y = static_cast<float>(state.passExtent.height);
  viewport.width = static_cast<float>(state.passExtent.width);
  viewport.height = -static_cast<float>(state.passExtent.height);
  viewport.minDepth = 0.0f;
  viewport.maxDepth = 1.0f;
  api->vkCmdSetViewport(state.commandBuffer, 0, 1, &viewport);
  const VkRect2D scissor = {{0, 0}, {state.passExtent.width, state.passExtent.height}};
  api->vkCmdSetScissor(state.commandBuffer, 0, 1, &scissor);

  // Fresh pass state, matching WebGPU render pass semantics.
  state.currentPipeline = nullptr;
  state.boundGroups.fill(nullptr);
  return OkStatus();
}

Status VulkanDevice::Impl::encodeSetPipeline(EncodingState& state,
                                             const SetPipelineCommand& setPipeline) {
  const RenderPipelineRecord* pipeline =
      internal::FindRecord(renderPipelines, setPipeline.pipelineId.slotIndex);
  if (!state.inRenderPass || pipeline == nullptr || pipeline->pipeline == VK_NULL_HANDLE) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("setPipeline: pipeline slot {} is not encodable",
                                setPipeline.pipelineId.slotIndex)};
  }
  api->vkCmdBindPipeline(state.commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->pipeline);
  state.currentPipeline = pipeline;
  return OkStatus();
}

Status VulkanDevice::Impl::encodeSetBindGroup(EncodingState& state,
                                              const SetBindGroupCommand& setBindGroup) {
  const BindGroupRecord* bindGroup =
      internal::FindRecord(bindGroups, setBindGroup.bindGroupId.slotIndex);
  if ((!state.inRenderPass && !state.inComputePass) || bindGroup == nullptr ||
      setBindGroup.index >= kMaxBindGroups) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("setBindGroup: bind group slot {} is not encodable",
                                setBindGroup.bindGroupId.slotIndex)};
  }
  // Descriptor sets bind lazily at draw: vkCmdBindDescriptorSets needs the pipeline layout,
  // and the RHI allows setBindGroup before setPipeline.
  state.boundGroups[setBindGroup.index] = bindGroup;
  return OkStatus();
}

Status VulkanDevice::Impl::encodeSetVertexBuffer(EncodingState& state,
                                                 const SetVertexBufferCommand& setVertexBuffer) {
  const BufferRecord* buffer = internal::FindRecord(buffers, setVertexBuffer.bufferId.slotIndex);
  if (!state.inRenderPass || buffer == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("setVertexBuffer: buffer slot {} is not encodable",
                                setVertexBuffer.bufferId.slotIndex)};
  }
  const VkDeviceSize offset = setVertexBuffer.offsetBytes;
  api->vkCmdBindVertexBuffers(state.commandBuffer, setVertexBuffer.slot, 1, &buffer->buffer,
                              &offset);
  return OkStatus();
}

Status VulkanDevice::Impl::encodeSetIndexBuffer(EncodingState& state,
                                                const SetIndexBufferCommand& setIndexBuffer) {
  const BufferRecord* buffer = internal::FindRecord(buffers, setIndexBuffer.bufferId.slotIndex);
  if (!state.inRenderPass || buffer == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("setIndexBuffer: buffer slot {} is not encodable",
                                setIndexBuffer.bufferId.slotIndex)};
  }
  // Deferred rather than bound here: an empty binding at the buffer end is valid for the encoder
  // but an invalid vkCmdBindIndexBuffer offset, and a zero-count draw never needs it.
  state.pendingIndexBinding = EncodingState::PendingIndexBinding{
      buffer->buffer, setIndexBuffer.offsetBytes,
      setIndexBuffer.format == IndexFormat::Uint16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32};
  return OkStatus();
}

Status VulkanDevice::Impl::encodeSetScissorRect(EncodingState& state,
                                                const SetScissorRectCommand& setScissor) {
  if (!state.inRenderPass) {
    return GpuError{GpuErrorType::InvalidState, "setScissorRect outside a render pass"};
  }
  const VkRect2D scissor = {
      {static_cast<int32_t>(setScissor.x), static_cast<int32_t>(setScissor.y)},
      {setScissor.width, setScissor.height}};
  api->vkCmdSetScissor(state.commandBuffer, 0, 1, &scissor);
  return OkStatus();
}

Status VulkanDevice::Impl::encodeSetViewport(EncodingState& state,
                                             const SetViewportCommand& setViewport) {
  if (!state.inRenderPass) {
    return GpuError{GpuErrorType::InvalidState, "setViewport outside a render pass"};
  }
  // Same y-flip as the pass default so explicit viewports keep WebGPU semantics.
  VkViewport viewport = {};
  viewport.x = setViewport.x;
  viewport.y = setViewport.y + setViewport.height;
  viewport.width = setViewport.width;
  viewport.height = -setViewport.height;
  viewport.minDepth = setViewport.minDepth;
  viewport.maxDepth = setViewport.maxDepth;
  api->vkCmdSetViewport(state.commandBuffer, 0, 1, &viewport);
  return OkStatus();
}

Status VulkanDevice::Impl::bindDrawDescriptorSets(EncodingState& state,
                                                  std::string_view operation) {
  if (!state.inRenderPass || state.currentPipeline == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("{} without an active pass and pipeline", operation)};
  }
  // Bind every set the pipeline layout declares. The encoder's draw-time validation
  // guarantees each declared group index is bound; this re-check fails closed anyway.
  for (uint32_t setIndex = 0; setIndex < state.currentPipeline->layout->descriptorSetCount;
       ++setIndex) {
    const BindGroupRecord* group = state.boundGroups[setIndex];
    if (group == nullptr) {
      return GpuError{GpuErrorType::InvalidState,
                      std::format("{}: pipeline layout requires bind group {} but none is bound",
                                  operation, setIndex)};
    }
    api->vkCmdBindDescriptorSets(state.commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 state.currentPipeline->layout->layout, setIndex, 1, &group->set, 0,
                                 nullptr);
  }
  return OkStatus();
}

Status VulkanDevice::Impl::encodeDraw(EncodingState& state, const DrawCommand& draw) {
  if (Status status = bindDrawDescriptorSets(state, "draw"); status.hasError()) {
    return status;
  }
  api->vkCmdDraw(state.commandBuffer, draw.vertexCount, draw.instanceCount, draw.firstVertex,
                 draw.firstInstance);
  return OkStatus();
}

Status VulkanDevice::Impl::encodeDrawIndexed(EncodingState& state, const DrawIndexedCommand& draw) {
  if (Status status = bindDrawDescriptorSets(state, "drawIndexed"); status.hasError()) {
    return status;
  }
  if (IsEmptyIndexedDraw(draw)) {
    return OkStatus();
  }
  // The encoder bounded this draw's index range inside the binding, so the offset is in range.
  if (state.pendingIndexBinding) {
    api->vkCmdBindIndexBuffer(state.commandBuffer, state.pendingIndexBinding->buffer,
                              state.pendingIndexBinding->offsetBytes,
                              state.pendingIndexBinding->indexType);
    state.pendingIndexBinding.reset();
  }
  api->vkCmdDrawIndexed(state.commandBuffer, draw.indexCount, draw.instanceCount, draw.firstIndex,
                        draw.baseVertex, draw.firstInstance);
  return OkStatus();
}

Status VulkanDevice::Impl::encodeEndRenderPass(EncodingState& state) {
  if (!state.inRenderPass) {
    return GpuError{GpuErrorType::InvalidState, "endRenderPass without an active render pass"};
  }
  api->vkCmdEndRenderPass(state.commandBuffer);
  state.inRenderPass = false;
  state.currentPipeline = nullptr;
  state.boundGroups.fill(nullptr);
  state.pendingIndexBinding.reset();
  return OkStatus();
}

Status VulkanDevice::Impl::encodeCopyTextureToBuffer(EncodingState& state,
                                                     const CopyTextureToBufferCommand& copy) {
  if (state.inRenderPass) {
    return GpuError{GpuErrorType::InvalidState, "copyTextureToBuffer inside a render pass"};
  }
  TextureRecord* texture = internal::FindRecord(textures, copy.textureId.slotIndex);
  const BufferRecord* buffer = internal::FindRecord(buffers, copy.bufferId.slotIndex);
  if (texture == nullptr || buffer == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    "copyTextureToBuffer: source texture or destination buffer is missing"};
  }
  // The shared validation enforces texel-size alignment; enforce 4-byte alignment on top,
  // uniformly. Vulkan's buffer-image copy rules ("Copies to and from Buffer Memory")
  // additionally require 4-byte-aligned bufferOffset for some queue/format combinations, so
  // rejecting the rare sub-4-byte offset (possible only for R8) keeps every copy portable.
  if (copy.layout.offsetBytes % 4 != 0) {
    return GpuError{
        GpuErrorType::Unsupported,
        std::format("copyTextureToBuffer: offsetBytes {} is not 4-byte aligned; the Vulkan "
                    "backend requires 4-byte-aligned copy offsets",
                    copy.layout.offsetBytes)};
  }

  transitionTexture(state.commandBuffer, copy.textureId.slotIndex, *texture,
                    TextureUsageKind::TransferRead);

  const uint32_t texelSize = TextureFormatBytesPerTexel(texture->format);
  VkBufferImageCopy copyRegion = {};
  copyRegion.bufferOffset = copy.layout.offsetBytes;
  copyRegion.bufferRowLength = copy.layout.bytesPerRow / texelSize;  // In texels.
  copyRegion.bufferImageHeight = copy.layout.rowsPerImage;
  copyRegion.imageSubresource = VkImageSubresourceLayers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copyRegion.imageOffset = VkOffset3D{0, 0, 0};
  copyRegion.imageExtent = VkExtent3D{copy.copySize.width, copy.copySize.height, 1};
  api->vkCmdCopyImageToBuffer(state.commandBuffer, texture->image,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer->buffer, 1, &copyRegion);

  // A CopyDst buffer may next be consumed through any other declared BufferUsage in this stream.
  // Preserve host readback while making the write visible to draw, shader, and transfer commands.
  VkBufferMemoryBarrier bufferBarrier = {};
  bufferBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  bufferBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  bufferBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_INDEX_READ_BIT |
                                VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT |
                                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                                VK_ACCESS_TRANSFER_WRITE_BIT;
  bufferBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  bufferBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  bufferBarrier.buffer = buffer->buffer;
  bufferBarrier.offset = 0;
  bufferBarrier.size = VK_WHOLE_SIZE;
  constexpr VkPipelineStageFlags kBufferConsumerStages =
      VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
      VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
  api->vkCmdPipelineBarrier(state.commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            kBufferConsumerStages, 0, 0, nullptr, 1, &bufferBarrier, 0, nullptr);
  return OkStatus();
}

std::optional<Status> VulkanDevice::Impl::encodeRenderCommand(EncodingState& state,
                                                              std::span<const Command> commands,
                                                              size_t commandIndex) {
  const Command& command = commands[commandIndex];
  if (const auto* beginPass = std::get_if<BeginRenderPassCommand>(&command)) {
    transitionRenderPassBoundTextures(state, commands, commandIndex);
    return beginEncodedRenderPass(state, *beginPass);
  } else if (const auto* setPipeline = std::get_if<SetPipelineCommand>(&command)) {
    return encodeSetPipeline(state, *setPipeline);
  } else if (const auto* setBindGroup = std::get_if<SetBindGroupCommand>(&command)) {
    return encodeSetBindGroup(state, *setBindGroup);
  } else if (const auto* setVertexBuffer = std::get_if<SetVertexBufferCommand>(&command)) {
    return encodeSetVertexBuffer(state, *setVertexBuffer);
  } else if (const auto* setIndexBuffer = std::get_if<SetIndexBufferCommand>(&command)) {
    return encodeSetIndexBuffer(state, *setIndexBuffer);
  } else if (const auto* setScissor = std::get_if<SetScissorRectCommand>(&command)) {
    return encodeSetScissorRect(state, *setScissor);
  } else if (const auto* setViewport = std::get_if<SetViewportCommand>(&command)) {
    return encodeSetViewport(state, *setViewport);
  } else if (const auto* draw = std::get_if<DrawCommand>(&command)) {
    return encodeDraw(state, *draw);
  } else if (const auto* drawIndexed = std::get_if<DrawIndexedCommand>(&command)) {
    return encodeDrawIndexed(state, *drawIndexed);
  } else if (std::get_if<EndRenderPassCommand>(&command) != nullptr) {
    return encodeEndRenderPass(state);
  }
  return std::nullopt;
}

Status VulkanDevice::Impl::beginEncodedComputePass(EncodingState& state) {
  state.inComputePass = true;
  state.currentComputePipeline = nullptr;
  state.boundGroups.fill(nullptr);
  return OkStatus();
}

Status VulkanDevice::Impl::encodeSetComputePipeline(EncodingState& state,
                                                    const SetComputePipelineCommand& setPipeline) {
  const ComputePipelineRecord* pipeline =
      internal::FindRecord(computePipelines, setPipeline.pipelineId.slotIndex);
  if (!state.inComputePass || pipeline == nullptr || pipeline->pipeline == VK_NULL_HANDLE) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("setPipeline: compute pipeline slot {} is not encodable",
                                setPipeline.pipelineId.slotIndex)};
  }
  api->vkCmdBindPipeline(state.commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline);
  state.currentComputePipeline = pipeline;
  return OkStatus();
}

Status VulkanDevice::Impl::encodeDispatchWorkgroups(EncodingState& state,
                                                    const DispatchWorkgroupsCommand& dispatch) {
  if (!state.inComputePass || state.currentComputePipeline == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    "dispatchWorkgroups without an active compute pass and pipeline"};
  }
  // Bind every set the pipeline layout declares. The encoder's dispatch-time validation
  // guarantees each declared group index is bound; this re-check fails closed anyway.
  for (uint32_t setIndex = 0; setIndex < state.currentComputePipeline->layout->descriptorSetCount;
       ++setIndex) {
    const BindGroupRecord* group = state.boundGroups[setIndex];
    if (group == nullptr) {
      return GpuError{GpuErrorType::InvalidState,
                      std::format("dispatchWorkgroups: pipeline layout requires bind group {} but "
                                  "none is bound",
                                  setIndex)};
    }
    transitionBoundTextures(state, *group);
    api->vkCmdBindDescriptorSets(state.commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                                 state.currentComputePipeline->layout->layout, setIndex, 1,
                                 &group->set, 0, nullptr);
  }
  api->vkCmdDispatch(state.commandBuffer, dispatch.workgroupCountX, dispatch.workgroupCountY,
                     dispatch.workgroupCountZ);
  return OkStatus();
}

Status VulkanDevice::Impl::encodeEndComputePass(EncodingState& state) {
  if (!state.inComputePass) {
    return GpuError{GpuErrorType::InvalidState, "endComputePass without an active compute pass"};
  }
  // Storage writes are not automatically visible to later reads. The only writable binding the
  // runtime declares is a write-only storage texture, so a compute pass can write images and
  // nothing else, and the edge out of it names exactly that: shader writes made available to the
  // shader and transfer reads that can consume them. The per-image layout transition a later
  // consumer needs is recorded separately, when that consumer is encoded.
  //
  // If a writable storage BUFFER binding kind ever enters the runtime, this edge must gain the
  // host-visibility half - HOST_READ at the host stage - because every buffer this backend
  // allocates is host-mapped and persistently mapped, so a kernel write to one would otherwise
  // never become visible to the mapping the host reads through.
  VkMemoryBarrier barrier = {};
  barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
  api->vkCmdPipelineBarrier(state.commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0, 1, &barrier, 0, nullptr, 0, nullptr);

  state.inComputePass = false;
  state.currentComputePipeline = nullptr;
  state.boundGroups.fill(nullptr);
  return OkStatus();
}

std::optional<Status> VulkanDevice::Impl::encodeComputeCommand(EncodingState& state,
                                                               std::span<const Command> commands,
                                                               size_t commandIndex) {
  const Command& command = commands[commandIndex];
  if (std::get_if<BeginComputePassCommand>(&command) != nullptr) {
    return beginEncodedComputePass(state);
  } else if (const auto* setPipeline = std::get_if<SetComputePipelineCommand>(&command)) {
    return encodeSetComputePipeline(state, *setPipeline);
  } else if (const auto* dispatch = std::get_if<DispatchWorkgroupsCommand>(&command)) {
    return encodeDispatchWorkgroups(state, *dispatch);
  } else if (std::get_if<EndComputePassCommand>(&command) != nullptr) {
    return encodeEndComputePass(state);
  }
  return std::nullopt;
}

Status VulkanDevice::Impl::encodeCopyTextureToTexture(EncodingState& state,
                                                      const CopyTextureToTextureCommand& copy) {
  if (state.inRenderPass) {
    return GpuError{GpuErrorType::InvalidState, "copyTextureToTexture inside a render pass"};
  }
  TextureRecord* source = internal::FindRecord(textures, copy.textureSrcId.slotIndex);
  TextureRecord* destination = internal::FindRecord(textures, copy.textureDstId.slotIndex);
  if (source == nullptr || destination == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    "copyTextureToTexture: source or destination texture is missing"};
  }

  // Both operands move to their transfer layouts first. The staged layout is recorded for each so
  // a later pass's transition prescan starts from what this copy actually left behind, rather
  // than from the layout the texture was created in.
  transitionTexture(state.commandBuffer, copy.textureSrcId.slotIndex, *source,
                    TextureUsageKind::TransferRead);
  transitionTexture(state.commandBuffer, copy.textureDstId.slotIndex, *destination,
                    TextureUsageKind::TransferWrite);

  VkImageCopy copyRegion = {};
  copyRegion.srcSubresource = VkImageSubresourceLayers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copyRegion.srcOffset = VkOffset3D{static_cast<int32_t>(copy.sourceOrigin.x),
                                    static_cast<int32_t>(copy.sourceOrigin.y), 0};
  copyRegion.dstSubresource = VkImageSubresourceLayers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copyRegion.dstOffset = VkOffset3D{static_cast<int32_t>(copy.destinationOrigin.x),
                                    static_cast<int32_t>(copy.destinationOrigin.y), 0};
  copyRegion.extent = VkExtent3D{copy.copySize.width, copy.copySize.height, 1};
  api->vkCmdCopyImage(state.commandBuffer, source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      destination->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);
  return OkStatus();
}

std::optional<Status> VulkanDevice::Impl::encodeCopyCommand(EncodingState& state,
                                                            const Command& command) {
  if (const auto* copy = std::get_if<CopyTextureToBufferCommand>(&command)) {
    return encodeCopyTextureToBuffer(state, *copy);
  } else if (const auto* textureCopy = std::get_if<CopyTextureToTextureCommand>(&command)) {
    return encodeCopyTextureToTexture(state, *textureCopy);
  }
  return std::nullopt;
}

Status VulkanDevice::Impl::encodeCommand(EncodingState& state, std::span<const Command> commands,
                                         size_t commandIndex) {
  if (std::optional<Status> status = encodeRenderCommand(state, commands, commandIndex)) {
    return *status;
  }
  if (std::optional<Status> status = encodeComputeCommand(state, commands, commandIndex)) {
    return *status;
  }
  if (std::optional<Status> status = encodeCopyCommand(state, commands[commandIndex])) {
    return *status;
  }
  return OkStatus();
}

Status VulkanDevice::Impl::encodeCommands(EncodingState& state, std::span<const Command> commands) {
  for (size_t commandIndex = 0; commandIndex < commands.size(); ++commandIndex) {
    if (Status status = encodeCommand(state, commands, commandIndex); status.hasError()) {
      return status;
    }
  }
  return OkStatus();
}

Status VulkanDevice::Impl::finishSubmission(uint64_t runtimeDeviceId, uint64_t submissionSerial,
                                            EncodingState& state, VkFence fence) {
  const auto failEncoding = [&](Status error) -> Status {
    discardEncoding(state);
    return error;
  };
  // A frame acquired from a surface comes back before the presentation engine has finished
  // reading it, so the first submission that writes that frame carries its wait.
  const ClaimedSurfaceWaits claimed = claimSurfaceWaits(encodedTextureSlots);
  const VkResult submitResult =
      submitToQueue(state.commandBuffers, fence, claimed.sync, state.progressEvents,
                    runtimeDeviceId, submissionSerial);
  if (internal::SubmissionWasRejected(submitResult)) {
    returnSurfaceWaits(claimed);
    api->vkDestroyFence(device, fence, nullptr);
    return failEncoding(internal::VkError("vkQueueSubmit", submitResult));
  }
  if (submitResult == VK_ERROR_DEVICE_LOST && drainAfterDeviceLoss(submitResult, "vkQueueSubmit")) {
    api->vkDestroyFence(device, fence, nullptr);
    return failEncoding(internal::VkError("vkQueueSubmit", submitResult));
  }
  if (submitResult != VK_SUCCESS) {
    executionUncertain = true;
    recordError(
        std::format("vkQueueSubmit completion unknown: {}", VkResultToString(submitResult)));
    syncStates.discardStaged();
  } else {
    syncStates.commitStaged();
  }

  InFlightSubmission submission;
  submission.serial = submissionSerial;
  submission.fence = fence;
  submission.commandBuffers = std::move(state.commandBuffers);
  submission.renderPasses = std::move(state.transientRenderPasses);
  submission.framebuffers = std::move(state.transientFramebuffers);
  submission.bufferWriteStaging = state.bufferWriteStaging;
  // The queue may run these buffers, so their events stay with the submission until it retires.
  submission.progressEvents = std::move(state.progressEvents);
  commitPendingBufferWrites(submissionSerial);
  inFlight.push_back(std::move(submission));
  return submitResult == VK_SUCCESS ? OkStatus()
                                    : Status(internal::VkError("vkQueueSubmit", submitResult));
}

Status VulkanDevice::Impl::encodeSubmittedCommandBuffer(EncodingState& state,
                                                        std::span<const Command> commands,
                                                        bool encodeQueuedWrites) {
  Result<VkCommandBuffer> commandBufferResult = allocateCommandBuffer();
  if (commandBufferResult.hasError()) {
    return std::move(commandBufferResult).error();
  }
  state.commandBuffer = commandBufferResult.result();
  state.commandBuffers.push_back(state.commandBuffer);

  VkCommandBufferBeginInfo beginInfo = {};
  beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (const VkResult result = api->vkBeginCommandBuffer(state.commandBuffer, &beginInfo);
      result != VK_SUCCESS) {
    return internal::VkError("vkBeginCommandBuffer", result);
  }

  if (encodeQueuedWrites) {
    if (Status status = encodePendingBufferWrites(state); status.hasError()) {
      return status;
    }
  }

  if (Status status = encodeCommands(state, commands); status.hasError()) {
    return status;
  }

  if (state.inRenderPass || state.inComputePass) {
    // The encoder state machine guarantees passes are ended before finish; fail closed anyway.
    return GpuError{GpuErrorType::InvalidState, "submitted command stream left a pass open"};
  }

  if (queueProgress != nullptr) {
    // Set once everything before it on the queue has finished, so a wait behind this buffer sees
    // the queue progress as each buffer finishes rather than only when a whole submission does.
    Result<VkEvent> progressEvent = queueProgress->acquire();
    if (progressEvent.hasError()) {
      return std::move(progressEvent).error();
    }
    state.progressEvents.push_back(progressEvent.result());
    api->vkCmdSetEvent(state.commandBuffer, progressEvent.result(),
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  }

  if (const VkResult result = api->vkEndCommandBuffer(state.commandBuffer); result != VK_SUCCESS) {
    return internal::VkError("vkEndCommandBuffer", result);
  }
  return OkStatus();
}

Status VulkanDevice::onSubmit(uint64_t submissionSerial,
                              std::span<const SubmittedCommandBuffer> commandBuffers) {
  DONNER_VULKAN_DEVICE_ENTRY();
  const std::unique_lock executionLock = impl_->lockExecution();
  if (isLost()) {
    return GpuError{GpuErrorType::DeviceLost, "submit: the Vulkan root is lost"};
  }
  Impl& impl = *impl_;

  // Transient objects created while encoding; on success they move into the in-flight record
  // and are destroyed when the fence signals, on failure they are destroyed here.
  Impl::EncodingState state;
  impl.encodedTextureSlots.clear();
  const auto failEncoding = [&](Status error) -> Status {
    // Recoverable failures leave the queue unchanged. Device loss can execute work, but its
    // layouts are undefined and the error latch prevents any later submission from using them.
    impl.discardEncoding(state);
    return error;
  };

  // The staged image layouts carry across the boundary between buffers, because a later buffer
  // of the same submission reads what an earlier one left behind: the barrier a sampled read
  // needs after a render pass wrote its texture is recorded in the buffer that samples it.
  for (size_t i = 0; i < commandBuffers.size(); ++i) {
    // Only the first buffer carries the queued writes: they are one staged batch for the whole
    // submission, and repeating them would copy each payload once per buffer.
    if (Status status =
            impl.encodeSubmittedCommandBuffer(state, commandBuffers[i].commands, i == 0);
        status.hasError()) {
      return failEncoding(std::move(status));
    }
  }

  VkFence fence = VK_NULL_HANDLE;
  VkFenceCreateInfo fenceInfo = {};
  fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  if (const VkResult result = impl_->api->vkCreateFence(impl.device, &fenceInfo, nullptr, &fence);
      result != VK_SUCCESS) {
    return failEncoding(internal::VkError("vkCreateFence", result));
  }

  if (impl.beforeQueueSubmitHookForTest) {
    std::function<void()> hook = std::exchange(impl.beforeQueueSubmitHookForTest, {});
    hook();
  }
  return impl.finishSubmission(deviceId(), submissionSerial, state, fence);
}

// ---------------------------------------------------------------------------
// Host buffer mapping
// ---------------------------------------------------------------------------

std::span<const uint8_t> VulkanDevice::Impl::MappingHost::mappableBytes(
    uint32_t bufferSlotIndex) const {
  const Impl::BufferRecord* record = internal::FindRecord(impl_.buffers, bufferSlotIndex);
  if (record == nullptr || record->allocation.mapped == nullptr) {
    return {};
  }
  // The allocator keeps every buffer host-visible, host-coherent and mapped for its lifetime, so
  // the pointer is already there and needs no flush or invalidate to read.
  return std::span<const uint8_t>(static_cast<const uint8_t*>(record->allocation.mapped),
                                  static_cast<size_t>(record->byteSize));
}

uint64_t VulkanDevice::Impl::MappingHost::completedSubmissionSerial() const {
  return device_.completedSerial();
}

MapWaitKind VulkanDevice::Impl::MappingHost::waitForSubmission(uint64_t serial,
                                                               double sliceSeconds) {
  if (device_.completedSerial() >= serial) {
    // Already done, so the wait below would return without blocking on anything; saying it used a
    // completion signal would credit the statistics with a wait that never happened.
    return MapWaitKind::Polled;
  }
  // vkWaitForFences blocks until the submission itself signals, so the slice is spent waiting on
  // a completion signal rather than rechecking readiness.
  (void)device_.waitForSerial(serial, sliceSeconds);
  return MapWaitKind::CompletionEvent;
}

bool VulkanDevice::Impl::MappingHost::deviceLost() const {
  // A loss any device over the root declares, including a bounded wait that gave up, ends a
  // mapping whether or not this device recorded an error of its own.
  return impl_.hasError() || device_.isLost();
}

Status VulkanDevice::onMapBufferAsync(uint32_t mappingSlotIndex, uint32_t bufferSlotIndex,
                                      MapMode /*mode*/, uint64_t offsetBytes, uint64_t byteCount) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  if (!impl_->mappingTable) {
    impl_->mappingHost.emplace(*this, *impl_);
    impl_->mappingTable.emplace(*impl_->mappingHost);
  }
  // A queued write has no serial yet: it is applied at the start of whichever submission happens
  // next, which can be unrelated work, so it would change the mapped bytes after the mapping had
  // already reported itself ready. Readiness cannot express that, so the mapping is refused until
  // the queue drains.
  if (impl_->hasPendingBufferWrite(bufferSlotIndex)) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("mapBufferAsync: buffer (slot {}) has a queued write that has not "
                                "been applied yet; submit before mapping",
                                bufferSlotIndex)};
  }
  const Impl::BufferRecord* record = internal::FindRecord(impl_->buffers, bufferSlotIndex);
  // A mapping observes work that was already submitted, so the serial is taken now rather than
  // when the wait starts: a submission issued after this call belongs to a later mapping.
  const uint64_t readySerial =
      std::max(bufferLastUseSerial(bufferSlotIndex), record != nullptr ? record->uploadSerial : 0);
  return impl_->mappingTable->begin(mappingSlotIndex, bufferSlotIndex, offsetBytes, byteCount,
                                    readySerial);
}

MapSliceReport VulkanDevice::onWaitMappingSlice(uint32_t mappingSlotIndex, double sliceSeconds) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (!impl_->mappingTable) {
    return MapSliceReport{.state = MapSliceState::Failed, .waitKind = MapWaitKind::Polled};
  }
  return impl_->mappingTable->waitSlice(mappingSlotIndex, sliceSeconds);
}

Result<std::span<const uint8_t>> VulkanDevice::onMappedBytes(uint32_t mappingSlotIndex) const {
  DONNER_VULKAN_DEVICE_ENTRY();
  // No error check here: the mapping table answers a failed or lost device as a device loss,
  // which is what a read after the driver reported one must see.
  if (!impl_->mappingTable) {
    return GpuError{GpuErrorType::InvalidHandle, "mappedBytes: this device has no open mappings"};
  }
  return impl_->mappingTable->bytes(mappingSlotIndex);
}

void VulkanDevice::onUnmapBuffer(uint32_t mappingSlotIndex) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->mappingTable) {
    impl_->mappingTable->release(mappingSlotIndex);
  }
}

// == Presentation ==============================================================================

bool VulkanDevice::supportsPresentation() const {
  return impl_->presentationEnabled;
}

void VulkanDevice::forceNextAcquireOutOfDateForTest(uint32_t surfaceSlotIndex) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (VulkanSwapchain* surface = impl_->surfaceAt(surfaceSlotIndex); surface != nullptr) {
    surface->forceNextAcquireOutOfDateForTest();
  }
}

void VulkanDevice::forceMinimumImageCountOnceForTest(uint32_t surfaceSlotIndex) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (VulkanSwapchain* surface = impl_->surfaceAt(surfaceSlotIndex); surface != nullptr) {
    surface->forceMinimumImageCountOnceForTest();
  }
}

VulkanDevice::SurfaceAcquisitionForTest VulkanDevice::surfaceAcquisitionForTest(
    uint32_t surfaceSlotIndex) const {
  DONNER_VULKAN_DEVICE_ENTRY();
  const VulkanSwapchain* surface = impl_->surfaceAt(surfaceSlotIndex);
  if (surface == nullptr) {
    return SurfaceAcquisitionForTest{};
  }
  return SurfaceAcquisitionForTest{
      true, surface->owesAcquireWaitForTest(), surface->frameRingSlotForTest(),
      surface->lastFencedRingSlotForTest(), surface->acquireRingSizeForTest()};
}

void* VulkanDevice::nativeInstance() const {
  return impl_->presentationEnabled ? impl_->instance : nullptr;
}

void VulkanDevice::forceSurfaceRetirementUnprovenForTest() {
  DONNER_VULKAN_DEVICE_ENTRY();
  impl_->executionUncertain = true;
}

void VulkanDevice::setBeforeExternalSurfaceQueryHookForTest(std::function<void()> hook) {
  DONNER_VULKAN_DEVICE_ENTRY();
  impl_->beforeExternalSurfaceQueryForTest = std::move(hook);
}

Status VulkanDevice::onCreateSurface(uint32_t slotIndex, const SurfaceDescriptor& descriptor) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  if (!impl_->presentationEnabled) {
    return GpuError{GpuErrorType::Unsupported,
                    "createSurface: this device was created without presentation support"};
  }

  std::shared_ptr<VulkanSurfaceRetirement> retirement;
  if (descriptor.native.kind == NativeSurfaceKind::EmbedderSurface && impl_->nativeRoot) {
    retirement = impl_->nativeRoot->findExternalSurface(descriptor.native.window);
    if (retirement == nullptr) {
      return GpuError{GpuErrorType::InvalidState,
                      "createSurface: the external surface is not registered on this root"};
    }
    if (!retirement->accept()) {
      return GpuError{GpuErrorType::InvalidState,
                      "createSurface: the external surface was already accepted or released"};
    }
    if (impl_->beforeExternalSurfaceQueryForTest) {
      std::function<void()> hook = std::exchange(impl_->beforeExternalSurfaceQueryForTest, {});
      hook();
    }
  }

  Result<std::unique_ptr<VulkanSwapchain>> surface =
      VulkanSwapchain::Create(impl_->surfaceContext(), descriptor);
  if (surface.hasError()) {
    if (retirement != nullptr) {
      retirement->retire();
    }
    return std::move(surface).error();
  }

  std::unique_ptr<VulkanSwapchain> swapchain = std::move(surface).result();
  if (retirement != nullptr) {
    swapchain->setRetirementSignal(std::move(retirement));
  }
  // Ending a frame submits on the queue from inside the swapchain, outside `submit`; the observer
  // still sees it, as it sees every other submission this device makes.
  swapchain->setQueueSubmissionCallback([this] { notifyObserverOfBackendSubmission(); });
  internal::SetSlot(impl_->surfaces, slotIndex, std::move(swapchain));
  internal::SetSlot(impl_->surfaceTextureSlots, slotIndex, std::optional<uint32_t>());
  return OkStatus();
}

Result<SurfaceCapabilities> VulkanDevice::onSurfaceCapabilities(uint32_t slotIndex) const {
  DONNER_VULKAN_DEVICE_ENTRY();
  const VulkanSwapchain* surface = impl_->surfaceAt(slotIndex);
  if (surface == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("surface slot {} has no Vulkan surface", slotIndex)};
  }
  return surface->capabilities();
}

Status VulkanDevice::onConfigureSurface(uint32_t slotIndex,
                                        const SurfaceConfiguration& configuration) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  VulkanSwapchain* surface = impl_->surfaceAt(slotIndex);
  if (surface == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("surface slot {} has no Vulkan surface", slotIndex)};
  }
  return surface->configure(configuration);
}

Result<SurfaceStatus> VulkanDevice::onAcquireCurrentTexture(uint32_t slotIndex,
                                                            uint32_t textureSlotIndex) {
  DONNER_VULKAN_DEVICE_ENTRY();
  const std::unique_lock executionLock = impl_->lockExecution();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  VulkanSwapchain* surface = impl_->surfaceAt(slotIndex);
  if (surface == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("surface slot {} has no Vulkan surface", slotIndex)};
  }

  Result<SurfaceStatus> status = surface->acquire();
  if (status.hasError()) {
    return status;
  }

  const VkImage frameImage = surface->currentImage();
  if (frameImage == VK_NULL_HANDLE) {
    return status;  // No frame came back; the runtime releases the slot it proposed.
  }

  const SurfaceConfiguration& configuration = *surface->configuration();
  Impl::TextureRecord record;
  record.image = frameImage;
  record.memory = VK_NULL_HANDLE;
  record.format = configuration.format;
  record.size = surface->extent();
  record.usage = configuration.usage;
  // The swapchain owns its images and releases them with itself, so this record borrows.
  record.ownsImage = false;
  internal::SetSlot(impl_->textures, textureSlotIndex, std::optional<Impl::TextureRecord>(record));
  // A frame comes out of the presentation engine with undefined contents, whatever the slot's
  // previous occupant was tracked in, and with the engine's own read as the last thing to have
  // touched it; the acquisition wait is what the first barrier has to be ordered after.
  impl_->syncStates.reset(textureSlotIndex, AcquiredFrameSyncState());
  internal::SetSlot(impl_->surfaceTextureSlots, slotIndex,
                    std::optional<uint32_t>(textureSlotIndex));
  surface->setFrameTextureSlot(textureSlotIndex);
  return status;
}

Result<SurfaceStatus> VulkanDevice::onPresentSurface(uint32_t slotIndex) {
  DONNER_VULKAN_DEVICE_ENTRY();
  const std::unique_lock executionLock = impl_->lockExecution();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  VulkanSwapchain* surface = impl_->surfaceAt(slotIndex);
  if (surface == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("surface slot {} has no Vulkan surface", slotIndex)};
  }

  const VkImage frameImage = surface->currentImage();
  const std::optional<uint32_t> textureSlot = slotIndex < impl_->surfaceTextureSlots.size()
                                                  ? impl_->surfaceTextureSlots[slotIndex]
                                                  : std::optional<uint32_t>();
  // What last touched the frame is the source scope of the barrier into the layout the
  // presentation engine reads; an untouched frame reports having touched nothing, which is
  // exactly the barrier a frame nobody drew into needs.
  TextureSyncState state;
  if (textureSlot.has_value()) {
    const Impl::TextureRecord* record = internal::FindRecord(impl_->textures, *textureSlot);
    if (record == nullptr || record->image != frameImage) {
      const Status abandoned = surface->abandon();
      impl_->releaseFrameTextureSlot(slotIndex, frameImage);
      if (abandoned.hasError()) {
        return std::move(abandoned).error();
      }
      return GpuError{GpuErrorType::InvalidState,
                      "presentSurface: the acquired texture was released or replaced; its frame "
                      "was discarded"};
    }
    state = impl_->syncStates.committedStateOf(*textureSlot);
  }

  Result<SurfaceStatus> status = surface->present(state);
  impl_->releaseFrameTextureSlot(slotIndex, frameImage);
  return status;
}

void VulkanDevice::onAbandonCurrentTexture(uint32_t slotIndex) {
  DONNER_VULKAN_DEVICE_ENTRY();
  const std::unique_lock executionLock = impl_->lockExecution();
  if (impl_->executionUncertain || impl_->surfaceLifetimeUnproven()) {
    return;
  }
  VulkanSwapchain* surface = impl_->surfaceAt(slotIndex);
  if (surface == nullptr) {
    return;
  }

  const VkImage frameImage = surface->currentImage();
  if (Status status = surface->abandon(); status.hasError()) {
    impl_->recordError(status.error().message);
  }
  impl_->releaseFrameTextureSlot(slotIndex, frameImage);
}

void VulkanDevice::onDestroySurface(uint32_t slotIndex) {
  DONNER_VULKAN_DEVICE_ENTRY();
  internal::SetSlot(impl_->surfaceTextureSlots, slotIndex, std::optional<uint32_t>());
  if (slotIndex >= impl_->surfaces.size()) {
    return;
  }
  std::unique_ptr<VulkanSwapchain> surface = std::move(impl_->surfaces[slotIndex]);
  if (!surface) {
    return;
  }
  if (impl_->executionUncertain || impl_->surfaceLifetimeUnproven() ||
      surface->prepareForDestruction().hasError()) {
    surface->markRetirementUnproven();
    surface->retainBefore(std::move(impl_->retainedSurfaces));
    impl_->retainedSurfaces = std::move(surface);
  }
}


}  // namespace donner::gpu::vulkan
