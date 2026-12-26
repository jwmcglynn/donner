/// @file
/// Vulkan resource creation, descriptor binding, texture export/registration, and destruction
/// hooks for \c donner::gpu::vulkan::VulkanDevice.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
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
#include "donner/gpu/GpuLimits.h"
#include "donner/gpu/vulkan/VulkanBufferAllocator.h"
#include "donner/gpu/vulkan/VulkanDeviceInternal.h"
#include "donner/gpu/vulkan/VulkanResourceState.h"

namespace donner::gpu::vulkan {

Status VulkanDevice::onCreateBuffer(uint32_t slotIndex, const BufferDescriptor& descriptor) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  Result<Impl::BufferRecord> record = impl_->createHostVisibleBuffer(
      descriptor.byteSize, internal::ToVkBufferUsage(descriptor.usage),
      std::string_view(descriptor.label));
  if (record.hasError()) {
    return std::move(record).error();
  }
  internal::SetSlot(impl_->buffers, slotIndex,
                    std::optional<Impl::BufferRecord>(std::move(record).result()));
  return OkStatus();
}

Status VulkanDevice::onCreateTexture(uint32_t slotIndex, const TextureDescriptor& descriptor) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  Impl& impl = *impl_;
  Impl::TextureRecord record;
  record.format = descriptor.format;
  record.size = descriptor.size;
  record.usage = descriptor.usage;

  VkImageCreateInfo imageInfo = {};
  imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  imageInfo.imageType = VK_IMAGE_TYPE_2D;
  imageInfo.format = internal::ToVkFormat(descriptor.format);
  imageInfo.extent = VkExtent3D{descriptor.size.width, descriptor.size.height, 1};
  imageInfo.mipLevels = 1;
  imageInfo.arrayLayers = 1;
  imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
  imageInfo.usage = internal::ToVkImageUsage(descriptor.usage);
  imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (const VkResult result =
          impl_->api->vkCreateImage(impl.device, &imageInfo, nullptr, &record.image);
      result != VK_SUCCESS) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("vkCreateImage ({}x{}) for '{}' failed with {}",
                                descriptor.size.width, descriptor.size.height,
                                std::string_view(descriptor.label), VkResultToString(result))};
  }

  VkMemoryRequirements requirements = {};
  impl_->api->vkGetImageMemoryRequirements(impl.device, record.image, &requirements);
  // Prefer device-local image memory; fall back to any compatible type (software
  // implementations may expose a single unified heap).
  std::optional<uint32_t> memoryType = internal::FindMemoryType(
      impl.memoryProperties, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (!memoryType) {
    memoryType = internal::FindMemoryType(impl.memoryProperties, requirements.memoryTypeBits, 0);
  }
  if (!memoryType) {
    impl.destroyTextureRecord(record);
    return GpuError{GpuErrorType::InvalidState,
                    std::format("no compatible memory type for texture '{}'",
                                std::string_view(descriptor.label))};
  }

  VkMemoryAllocateInfo allocateInfo = {};
  allocateInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  allocateInfo.allocationSize = requirements.size;
  allocateInfo.memoryTypeIndex = *memoryType;
  if (const VkResult result =
          impl_->api->vkAllocateMemory(impl.device, &allocateInfo, nullptr, &record.memory);
      result != VK_SUCCESS) {
    impl.destroyTextureRecord(record);
    return GpuError{GpuErrorType::InvalidState,
                    std::format("vkAllocateMemory of {} bytes for texture '{}' failed with {}",
                                requirements.size, std::string_view(descriptor.label),
                                VkResultToString(result))};
  }
  if (const VkResult result =
          impl_->api->vkBindImageMemory(impl.device, record.image, record.memory, 0);
      result != VK_SUCCESS) {
    impl.destroyTextureRecord(record);
    return internal::VkError("vkBindImageMemory", result);
  }

  record.allocation = std::make_shared<internal::VulkanImageAllocation>(
      impl.nativeRoot, impl.api, impl.device, record.image, record.memory);
  record.ownsImage = false;  // The shared allocation now owns both native handles.
  record.memory = VK_NULL_HANDLE;
  internal::SetSlot(impl.textures, slotIndex,
                    std::optional<Impl::TextureRecord>(std::move(record)));
  return OkStatus();
}

bool VulkanDevice::onOwnsTextureBacking(uint32_t slotIndex) const {
  const Impl::TextureRecord* record = internal::FindRecord(impl_->textures, slotIndex);
  return record != nullptr && record->allocation != nullptr && !record->registered;
}

BackendDeviceIdentity VulkanDevice::backendDeviceIdentity() const {
  return impl_->nativeRoot != nullptr
             ? BackendDeviceIdentity{&internal::kVulkanTextureShareFamily, impl_->nativeRoot.get()}
             : BackendDeviceIdentity{};
}

Result<BackendTextureExport> VulkanDevice::onExportTexture(uint32_t slotIndex) {
  DONNER_VULKAN_DEVICE_ENTRY();
  const Impl::TextureRecord* record = internal::FindRecord(impl_->textures, slotIndex);
  if (record == nullptr || record->registered) {
    return GpuError{GpuErrorType::InvalidState,
                    "exportTexture: the Vulkan slot does not own a live image"};
  }
  if (record->allocation == nullptr) {
    // A swapchain owns its acquired images and may recycle one at presentation. This runtime
    // cannot retain a borrowed frame image for a sibling alias beyond that handoff.
    return GpuError{GpuErrorType::Unsupported,
                    "exportTexture: a Vulkan surface frame cannot be registered"};
  }
  BackendTextureExport exported;
  exported.backing =
      std::make_shared<Impl::ExportedImage>(*record, impl_->syncStates.share(slotIndex));
  exported.ordering = SourceOrdering::SharedQueue;
  return exported;
}

Status VulkanDevice::onRegisterTexture(uint32_t slotIndex, const ExportedTextureBacking& backing) {
  DONNER_VULKAN_DEVICE_ENTRY();
  const auto& exported = static_cast<const Impl::ExportedImage&>(backing);
  if (exported.record.allocation == nullptr ||
      exported.record.allocation->root != impl_->nativeRoot) {
    return GpuError{GpuErrorType::DeviceMismatch,
                    "registerTexture: the Vulkan image belongs to a different native root"};
  }
  if (!impl_->syncStates.alias(slotIndex, exported.state)) {
    return GpuError{GpuErrorType::InvalidState,
                    "registerTexture: the Vulkan export has no image layout state"};
  }
  Impl::TextureRecord registered = exported.record;
  registered.registered = true;
  registered.ownsImage = false;
  registered.memory = VK_NULL_HANDLE;
  internal::SetSlot(impl_->textures, slotIndex,
                    std::optional<Impl::TextureRecord>(std::move(registered)));
  return OkStatus();
}

Status VulkanDevice::onCreateTextureView(uint32_t slotIndex, uint32_t textureSlotIndex,
                                         const TextureViewDescriptor& descriptor) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  const Impl::TextureRecord* texture = internal::FindRecord(impl_->textures, textureSlotIndex);
  if (texture == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("texture slot {} has no Vulkan image", textureSlotIndex)};
  }

  // Vulkan accepts a view only of an image created with one of these usages
  // (VUID-VkImageViewCreateInfo-image-04441). A view of any other texture keeps its slot with no
  // native view, and binding it is refused before it gets here.
  constexpr VkImageUsageFlags kViewableImageUsage =
      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
      VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
  if ((internal::ToVkImageUsage(texture->usage) & kViewableImageUsage) == 0) {
    internal::SetSlot(impl_->textureViews, slotIndex,
                      std::optional<Impl::TextureViewRecord>(
                          Impl::TextureViewRecord{VK_NULL_HANDLE, textureSlotIndex}));
    return OkStatus();
  }

  VkImageViewCreateInfo viewInfo = {};
  viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  viewInfo.image = texture->image;
  viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
  viewInfo.format = internal::ToVkFormat(texture->format);
  viewInfo.subresourceRange = internal::FullColorRange();
  VkImageView view = VK_NULL_HANDLE;
  if (const VkResult result =
          impl_->api->vkCreateImageView(impl_->device, &viewInfo, nullptr, &view);
      result != VK_SUCCESS) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("vkCreateImageView for '{}' failed with {}",
                                std::string_view(descriptor.label), VkResultToString(result))};
  }

  internal::SetSlot(
      impl_->textureViews, slotIndex,
      std::optional<Impl::TextureViewRecord>(Impl::TextureViewRecord{view, textureSlotIndex}));
  return OkStatus();
}

Status VulkanDevice::onCreateSampler(uint32_t slotIndex, const SamplerDescriptor& descriptor) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  VkSamplerCreateInfo samplerInfo = {};
  samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  samplerInfo.magFilter = internal::ToVkFilter(descriptor.magFilter);
  samplerInfo.minFilter = internal::ToVkFilter(descriptor.minFilter);
  samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  samplerInfo.addressModeU = internal::ToVkAddressMode(descriptor.addressModeU);
  samplerInfo.addressModeV = internal::ToVkAddressMode(descriptor.addressModeV);
  samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  samplerInfo.anisotropyEnable = VK_FALSE;
  samplerInfo.maxAnisotropy = 1.0f;
  samplerInfo.compareEnable = VK_FALSE;
  samplerInfo.compareOp = VK_COMPARE_OP_NEVER;
  samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
  samplerInfo.unnormalizedCoordinates = VK_FALSE;

  VkSampler sampler = VK_NULL_HANDLE;
  if (const VkResult result =
          impl_->api->vkCreateSampler(impl_->device, &samplerInfo, nullptr, &sampler);
      result != VK_SUCCESS) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("vkCreateSampler for '{}' failed with {}",
                                std::string_view(descriptor.label), VkResultToString(result))};
  }
  internal::SetSlot(impl_->samplers, slotIndex, sampler);
  return OkStatus();
}

Status VulkanDevice::onCreateBindGroupLayout(uint32_t slotIndex,
                                             const BindGroupLayoutDescriptor& descriptor) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  std::vector<VkDescriptorSetLayoutBinding> bindings;
  bindings.reserve(descriptor.entries.size());
  for (const BindGroupLayoutEntry& entry : descriptor.entries) {
    VkDescriptorSetLayoutBinding binding = {};
    binding.binding = entry.binding;
    binding.descriptorType = internal::ToVkDescriptorType(entry.type);
    binding.descriptorCount = 1;
    binding.stageFlags = internal::ToVkShaderStages(entry.visibility);
    bindings.push_back(binding);
  }

  VkDescriptorSetLayoutCreateInfo layoutInfo = {};
  layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  layoutInfo.bindingCount = static_cast<uint32_t>(bindings.size());
  layoutInfo.pBindings = bindings.data();

  VkDescriptorSetLayout layout = VK_NULL_HANDLE;
  if (const VkResult result =
          impl_->api->vkCreateDescriptorSetLayout(impl_->device, &layoutInfo, nullptr, &layout);
      result != VK_SUCCESS) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("vkCreateDescriptorSetLayout for '{}' failed with {}",
                                std::string_view(descriptor.label), VkResultToString(result))};
  }
  internal::SetSlot(
      impl_->bindGroupLayouts, slotIndex,
      std::optional<Impl::BindGroupLayoutRecord>(Impl::BindGroupLayoutRecord{layout, descriptor}));
  return OkStatus();
}

Status VulkanDevice::Impl::bindDescriptorResource(const BindGroupEntry& entry, size_t index,
                                                  std::vector<VkDescriptorBufferInfo>& bufferInfos,
                                                  std::vector<VkDescriptorImageInfo>& imageInfos,
                                                  BindGroupRecord& record,
                                                  VkWriteDescriptorSet& write) {
  if (const BufferBinding* bufferBinding = std::get_if<BufferBinding>(&entry.resource)) {
    const BufferRecord* buffer = internal::FindRecord(buffers, bufferBinding->buffer.slotIndex());
    if (buffer == nullptr) {
      return GpuError{GpuErrorType::InvalidState,
                      std::format("bind group binding {} does not resolve to a Vulkan "
                                  "buffer",
                                  entry.binding)};
    }
    bufferInfos[index] = VkDescriptorBufferInfo{buffer->buffer, bufferBinding->offsetBytes,
                                                bufferBinding->sizeBytes};
    write.pBufferInfo = &bufferInfos[index];
  } else if (const TextureViewBinding* viewBinding =
                 std::get_if<TextureViewBinding>(&entry.resource)) {
    const TextureViewRecord* view =
        internal::FindRecord(textureViews, viewBinding->view.slotIndex());
    if (view == nullptr || view->view == VK_NULL_HANDLE) {
      return GpuError{GpuErrorType::InvalidState,
                      std::format("bind group binding {} does not resolve to a Vulkan "
                                  "image view",
                                  entry.binding)};
    }
    // A storage image is written through, so its descriptor declares GENERAL; a sampled image
    // declares the read-only layout. Either way the slot is snapshotted so onSubmit can
    // pre-transition it before a pass that binds this group.
    const bool storageImage = write.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    const VkImageLayout declaredLayout =
        storageImage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    imageInfos[index] = VkDescriptorImageInfo{VK_NULL_HANDLE, view->view, declaredLayout};
    write.pImageInfo = &imageInfos[index];
    if (storageImage) {
      record.storageTextureSlots.push_back(view->textureSlot);
    } else {
      record.sampledTextureSlots.push_back(view->textureSlot);
    }
  } else if (const SamplerBinding* samplerBinding = std::get_if<SamplerBinding>(&entry.resource)) {
    const uint32_t samplerSlot = samplerBinding->sampler.slotIndex();
    const VkSampler sampler =
        samplerSlot < samplers.size() ? samplers[samplerSlot] : VK_NULL_HANDLE;
    if (sampler == VK_NULL_HANDLE) {
      return GpuError{GpuErrorType::InvalidState,
                      std::format("bind group binding {} does not resolve to a Vulkan "
                                  "sampler",
                                  entry.binding)};
    }
    imageInfos[index] = VkDescriptorImageInfo{sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    write.pImageInfo = &imageInfos[index];
  }
  return OkStatus();
}

Status VulkanDevice::onCreateBindGroup(uint32_t slotIndex, const BindGroupDescriptor& descriptor) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  Impl& impl = *impl_;
  // The base class validated the layout reference before this hook; the layout descriptor was
  // snapshotted at layout creation, so descriptor types come from creation-time state (never a
  // by-slot lookup at encode time).
  const Impl::BindGroupLayoutRecord* layout =
      internal::FindRecord(impl.bindGroupLayouts, descriptor.layout.slotIndex());
  if (layout == nullptr) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("bind group layout slot {} has no Vulkan-side layout",
                                descriptor.layout.slotIndex())};
  }

  // One dedicated pool per bind group, sized exactly to the group's descriptor counts;
  // destroying the pool frees the set.
  const std::vector<VkDescriptorPoolSize> poolSizes =
      internal::DescriptorPoolSizesFor(layout->descriptor);

  Impl::BindGroupRecord record;
  VkDescriptorPoolCreateInfo poolInfo = {};
  poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  poolInfo.maxSets = 1;
  poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
  poolInfo.pPoolSizes = poolSizes.data();
  if (const VkResult result =
          impl_->api->vkCreateDescriptorPool(impl.device, &poolInfo, nullptr, &record.pool);
      result != VK_SUCCESS) {
    return internal::VkError("vkCreateDescriptorPool", result);
  }

  VkDescriptorSetAllocateInfo allocateInfo = {};
  allocateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  allocateInfo.descriptorPool = record.pool;
  allocateInfo.descriptorSetCount = 1;
  allocateInfo.pSetLayouts = &layout->layout;
  if (const VkResult result =
          impl_->api->vkAllocateDescriptorSets(impl.device, &allocateInfo, &record.set);
      result != VK_SUCCESS) {
    impl_->api->vkDestroyDescriptorPool(impl.device, record.pool, nullptr);
    return internal::VkError("vkAllocateDescriptorSets", result);
  }

  // Write every descriptor now. Entry resources were validated live by the base class, and
  // submissions re-validate them, so a stale set can never be consumed by the GPU.
  const size_t entryCount = descriptor.entries.size();
  std::vector<VkDescriptorBufferInfo> bufferInfos(entryCount);
  std::vector<VkDescriptorImageInfo> imageInfos(entryCount);
  std::vector<VkWriteDescriptorSet> writes;
  writes.reserve(entryCount);

  Status bindStatus = OkStatus();
  for (size_t i = 0; i < entryCount; ++i) {
    const BindGroupEntry& entry = descriptor.entries[i];
    VkDescriptorType descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    if (!internal::FindDescriptorTypeForBinding(layout->descriptor, entry.binding,
                                                descriptorType)) {
      bindStatus =
          GpuError{GpuErrorType::InvalidState,
                   std::format("bind group entry binding {} has no layout entry", entry.binding)};
      break;
    }

    VkWriteDescriptorSet write = {};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = record.set;
    write.dstBinding = entry.binding;
    write.dstArrayElement = 0;
    write.descriptorCount = 1;
    write.descriptorType = descriptorType;

    bindStatus = impl.bindDescriptorResource(entry, i, bufferInfos, imageInfos, record, write);
    if (bindStatus.hasError()) {
      break;
    }
    writes.push_back(write);
  }
  if (bindStatus.hasError()) {
    impl_->api->vkDestroyDescriptorPool(impl.device, record.pool, nullptr);
    return bindStatus;
  }

  impl_->api->vkUpdateDescriptorSets(impl.device, static_cast<uint32_t>(writes.size()),
                                     writes.data(), 0, nullptr);
  internal::SetSlot(impl.bindGroups, slotIndex, std::optional<Impl::BindGroupRecord>(record));
  return OkStatus();
}

Status VulkanDevice::onCreatePipelineLayout(uint32_t slotIndex,
                                            const PipelineLayoutDescriptor& descriptor) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  Impl& impl = *impl_;
  std::vector<VkDescriptorSetLayout> setLayouts;
  setLayouts.reserve(descriptor.bindGroupLayouts.size());
  for (const BindGroupLayoutRef& layoutRef : descriptor.bindGroupLayouts) {
    const Impl::BindGroupLayoutRecord* layout =
        internal::FindRecord(impl.bindGroupLayouts, layoutRef.slotIndex());
    if (layout == nullptr) {
      return GpuError{GpuErrorType::InvalidState,
                      std::format("bind group layout slot {} has no Vulkan-side layout",
                                  layoutRef.slotIndex())};
    }
    setLayouts.push_back(layout->layout);
  }

  VkPipelineLayoutCreateInfo layoutInfo = {};
  layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  layoutInfo.setLayoutCount = static_cast<uint32_t>(setLayouts.size());
  layoutInfo.pSetLayouts = setLayouts.empty() ? nullptr : setLayouts.data();

  VkPipelineLayout layout = VK_NULL_HANDLE;
  if (const VkResult result =
          impl_->api->vkCreatePipelineLayout(impl.device, &layoutInfo, nullptr, &layout);
      result != VK_SUCCESS) {
    return GpuError{GpuErrorType::InvalidState,
                    std::format("vkCreatePipelineLayout for '{}' failed with {}",
                                std::string_view(descriptor.label), VkResultToString(result))};
  }

  auto handle = std::make_shared<Impl::PipelineLayoutHandle>();
  handle->api = impl.api;
  handle->device = impl.device;
  handle->layout = layout;
  handle->descriptorSetCount = static_cast<uint32_t>(setLayouts.size());
  internal::SetSlot(impl.pipelineLayouts, slotIndex, std::move(handle));
  return OkStatus();
}

Status VulkanDevice::onCreateShaderModule(uint32_t slotIndex,
                                          const ShaderModuleDescriptor& descriptor) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  if (descriptor.sourceKind != ShaderSourceKind::Spirv) {
    return GpuError{GpuErrorType::Unsupported, "the Vulkan backend consumes SPIR-V only"};
  }

  VkShaderModuleCreateInfo moduleInfo = {};
  moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  moduleInfo.codeSize = descriptor.spirvWords.size() * sizeof(uint32_t);
  moduleInfo.pCode = descriptor.spirvWords.data();

  VkShaderModule module = VK_NULL_HANDLE;
  if (const VkResult result =
          impl_->api->vkCreateShaderModule(impl_->device, &moduleInfo, nullptr, &module);
      result != VK_SUCCESS) {
    return GpuError{GpuErrorType::InvalidDescriptor,
                    std::format("vkCreateShaderModule for '{}' failed with {}",
                                std::string_view(descriptor.label), VkResultToString(result))};
  }
  internal::SetSlot(impl_->shaderModules, slotIndex, module);
  return OkStatus();
}

Status VulkanDevice::onCreateRenderPipeline(uint32_t slotIndex,
                                            const RenderPipelineDescriptor& descriptor) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  Impl& impl = *impl_;

  const uint32_t layoutSlot = descriptor.layout.slotIndex();
  const std::shared_ptr<Impl::PipelineLayoutHandle> layout =
      layoutSlot < impl.pipelineLayouts.size() ? impl.pipelineLayouts[layoutSlot] : nullptr;
  if (layout == nullptr || layout->layout == VK_NULL_HANDLE) {
    return GpuError{
        GpuErrorType::InvalidState,
        std::format("pipeline layout slot {} has no Vulkan pipeline layout", layoutSlot)};
  }

  VkShaderModule vertexModule = VK_NULL_HANDLE;
  VkShaderModule fragmentModule = VK_NULL_HANDLE;
  if (!impl.lookupShaderModules(descriptor, vertexModule, fragmentModule)) {
    return GpuError{GpuErrorType::InvalidState,
                    "render pipeline references a shader module with no Vulkan module"};
  }

  // Compatibility render pass for pipeline creation: per the specification's render pass
  // compatibility rules, load/store ops and layouts do not affect compatibility, so the
  // per-submission passes (matching formats, single sample, same attachment count) are
  // compatible with this one.
  std::vector<VkAttachmentDescription> attachments;
  std::vector<VkAttachmentReference> colorRefs;
  internal::BuildCompatibilityAttachments(descriptor.fragment, attachments, colorRefs);

  VkSubpassDescription subpass = {};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = static_cast<uint32_t>(colorRefs.size());
  subpass.pColorAttachments = colorRefs.data();

  VkRenderPassCreateInfo renderPassInfo = {};
  renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  renderPassInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
  renderPassInfo.pAttachments = attachments.data();
  renderPassInfo.subpassCount = 1;
  renderPassInfo.pSubpasses = &subpass;

  VkRenderPass compatRenderPass = VK_NULL_HANDLE;
  if (const VkResult result =
          impl_->api->vkCreateRenderPass(impl.device, &renderPassInfo, nullptr, &compatRenderPass);
      result != VK_SUCCESS) {
    return internal::VkError("vkCreateRenderPass (pipeline compatibility)", result);
  }

  const std::string vertexEntryPoint = descriptor.vertex.entryPoint.str();
  const std::string fragmentEntryPoint = descriptor.fragment.entryPoint.str();
  VkPipelineShaderStageCreateInfo stages[2] = {};
  stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[0].module = vertexModule;
  stages[0].pName = vertexEntryPoint.c_str();
  stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  stages[1].module = fragmentModule;
  stages[1].pName = fragmentEntryPoint.c_str();

  // Vertex input: vertex buffer slot N maps directly to Vulkan vertex input binding N.
  std::vector<VkVertexInputBindingDescription> vertexBindings;
  std::vector<VkVertexInputAttributeDescription> vertexAttributes;
  internal::BuildVertexInputDescriptions(descriptor.vertex, vertexBindings, vertexAttributes);

  VkPipelineVertexInputStateCreateInfo vertexInput = {};
  vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
  vertexInput.vertexBindingDescriptionCount = static_cast<uint32_t>(vertexBindings.size());
  vertexInput.pVertexBindingDescriptions = vertexBindings.empty() ? nullptr : vertexBindings.data();
  vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(vertexAttributes.size());
  vertexInput.pVertexAttributeDescriptions =
      vertexAttributes.empty() ? nullptr : vertexAttributes.data();

  VkPipelineInputAssemblyStateCreateInfo inputAssembly = {};
  inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  inputAssembly.topology = internal::ToVkTopology(descriptor.topology);
  inputAssembly.primitiveRestartEnable = VK_FALSE;

  // Viewport and scissor are dynamic; counts are still required.
  VkPipelineViewportStateCreateInfo viewportState = {};
  viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewportState.viewportCount = 1;
  viewportState.scissorCount = 1;

  // Front face is counter-clockwise: with the negative-viewport-height flip the framebuffer
  // coordinate mapping matches WebGPU exactly, so WebGPU's CCW default carries over unchanged.
  VkPipelineRasterizationStateCreateInfo rasterization = {};
  rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rasterization.depthClampEnable = VK_FALSE;
  rasterization.rasterizerDiscardEnable = VK_FALSE;
  rasterization.polygonMode = VK_POLYGON_MODE_FILL;
  rasterization.cullMode = internal::ToVkCullMode(descriptor.cullMode);
  rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  rasterization.depthBiasEnable = VK_FALSE;
  rasterization.lineWidth = 1.0f;

  VkPipelineMultisampleStateCreateInfo multisample = {};
  multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

  const std::vector<VkPipelineColorBlendAttachmentState> blendAttachments =
      internal::BuildBlendAttachments(descriptor.fragment);

  VkPipelineColorBlendStateCreateInfo colorBlend = {};
  colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  colorBlend.logicOpEnable = VK_FALSE;
  colorBlend.attachmentCount = static_cast<uint32_t>(blendAttachments.size());
  colorBlend.pAttachments = blendAttachments.data();

  const VkDynamicState dynamicStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dynamicState = {};
  dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dynamicState.dynamicStateCount = 2;
  dynamicState.pDynamicStates = dynamicStates;

  VkGraphicsPipelineCreateInfo pipelineInfo = {};
  pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pipelineInfo.stageCount = 2;
  pipelineInfo.pStages = stages;
  pipelineInfo.pVertexInputState = &vertexInput;
  pipelineInfo.pInputAssemblyState = &inputAssembly;
  pipelineInfo.pViewportState = &viewportState;
  pipelineInfo.pRasterizationState = &rasterization;
  pipelineInfo.pMultisampleState = &multisample;
  pipelineInfo.pColorBlendState = &colorBlend;
  pipelineInfo.pDynamicState = &dynamicState;
  pipelineInfo.layout = layout->layout;
  pipelineInfo.renderPass = compatRenderPass;
  pipelineInfo.subpass = 0;
  pipelineInfo.basePipelineHandle = VK_NULL_HANDLE;
  pipelineInfo.basePipelineIndex = -1;

  VkPipeline pipeline = VK_NULL_HANDLE;
  if (const VkResult result = impl_->api->vkCreateGraphicsPipelines(
          impl.device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);
      result != VK_SUCCESS) {
    impl_->api->vkDestroyRenderPass(impl.device, compatRenderPass, nullptr);
    return GpuError{GpuErrorType::InvalidDescriptor,
                    std::format("vkCreateGraphicsPipelines for '{}' failed with {}",
                                std::string_view(descriptor.label), VkResultToString(result))};
  }

  internal::SetSlot(impl.renderPipelines, slotIndex,
                    std::optional<Impl::RenderPipelineRecord>(
                        Impl::RenderPipelineRecord{pipeline, compatRenderPass, layout}));
  return OkStatus();
}

void VulkanDevice::Impl::destroyBufferSlot(uint32_t slotIndex) {
  if (BufferRecord* record = internal::FindRecord(buffers, slotIndex)) {
    if (record->uploadSerial > completedSerialValue) {
      const auto submission =
          std::ranges::find_if(inFlight, [&](const InFlightSubmission& pending) {
            return pending.serial == record->uploadSerial;
          });
      UTILS_RELEASE_ASSERT(submission != inFlight.end());
      submission->retiredBuffers.push_back(*record);
    } else {
      destroyBufferRecord(*record);
    }
    buffers[slotIndex].reset();
  }
}

void VulkanDevice::Impl::destroyTextureSlot(uint32_t slotIndex) {
  if (TextureRecord* record = internal::FindRecord(textures, slotIndex)) {
    // The latest queued upload covers earlier copies on this in-order queue.
    auto pending = std::find_if(pendingUploads.rbegin(), pendingUploads.rend(),
                                [slotIndex](const PendingUpload& upload) {
                                  return upload.textureSlot == slotIndex && !upload.retiredTexture;
                                });
    if (pending != pendingUploads.rend()) {
      pending->retiredTexture = *record;
    } else {
      destroyTextureRecord(*record);
    }
    textures[slotIndex].reset();
    // The slot is recyclable now, and a new image in it has touched nothing; leaving this
    // texture's state behind would have the next one's first barrier wait on work that ran
    // against an image that no longer exists.
    syncStates.forget(slotIndex);
  }
}

void VulkanDevice::Impl::destroyTextureViewSlot(uint32_t slotIndex) {
  if (TextureViewRecord* record = internal::FindRecord(textureViews, slotIndex)) {
    internal::DestroyIfSet(device, record->view, api->vkDestroyImageView);
    textureViews[slotIndex].reset();
  }
}

void VulkanDevice::Impl::destroySamplerSlot(uint32_t slotIndex) {
  if (slotIndex < samplers.size()) {
    internal::DestroyIfSet(device, samplers[slotIndex], api->vkDestroySampler);
  }
}

void VulkanDevice::Impl::destroyBindGroupLayoutSlot(uint32_t slotIndex) {
  if (BindGroupLayoutRecord* record = internal::FindRecord(bindGroupLayouts, slotIndex)) {
    internal::DestroyIfSet(device, record->layout, api->vkDestroyDescriptorSetLayout);
    bindGroupLayouts[slotIndex].reset();
  }
}

void VulkanDevice::Impl::destroyBindGroupSlot(uint32_t slotIndex) {
  if (BindGroupRecord* record = internal::FindRecord(bindGroups, slotIndex)) {
    internal::DestroyIfSet(device, record->pool, api->vkDestroyDescriptorPool);
    bindGroups[slotIndex].reset();
  }
}

void VulkanDevice::Impl::destroyPipelineLayoutSlot(uint32_t slotIndex) {
  if (slotIndex < pipelineLayouts.size()) {
    // Pipelines retain the layout through the shared handle; dropping the slot's reference
    // destroys the VkPipelineLayout once the last pipeline using it is destroyed.
    pipelineLayouts[slotIndex].reset();
  }
}

void VulkanDevice::Impl::destroyShaderModuleSlot(uint32_t slotIndex) {
  if (slotIndex < shaderModules.size()) {
    // Per the specification, a shader module may be destroyed while pipelines created from it
    // are still in use.
    internal::DestroyIfSet(device, shaderModules[slotIndex], api->vkDestroyShaderModule);
  }
}

void VulkanDevice::Impl::destroyRenderPipelineSlot(uint32_t slotIndex) {
  if (RenderPipelineRecord* record = internal::FindRecord(renderPipelines, slotIndex)) {
    internal::DestroyIfSet(device, record->pipeline, api->vkDestroyPipeline);
    internal::DestroyIfSet(device, record->compatRenderPass, api->vkDestroyRenderPass);
    renderPipelines[slotIndex].reset();  // Releases the retained pipeline layout.
  }
}

Status VulkanDevice::onCreateComputePipeline(uint32_t slotIndex,
                                             const ComputePipelineDescriptor& descriptor) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->hasError()) {
    return GpuError{GpuErrorType::InvalidState, impl_->errorMessage()};
  }
  Impl& impl = *impl_;

  const uint32_t layoutSlot = descriptor.layout.slotIndex();
  const std::shared_ptr<Impl::PipelineLayoutHandle> layout =
      layoutSlot < impl.pipelineLayouts.size() ? impl.pipelineLayouts[layoutSlot] : nullptr;
  if (layout == nullptr || layout->layout == VK_NULL_HANDLE) {
    return GpuError{
        GpuErrorType::InvalidState,
        std::format("pipeline layout slot {} has no Vulkan pipeline layout", layoutSlot)};
  }
  const uint32_t moduleSlot = descriptor.compute.module.slotIndex();
  const VkShaderModule module =
      moduleSlot < impl.shaderModules.size() ? impl.shaderModules[moduleSlot] : VK_NULL_HANDLE;
  if (module == VK_NULL_HANDLE) {
    return GpuError{GpuErrorType::InvalidState,
                    "compute pipeline references a shader module with no Vulkan module"};
  }

  const std::string entryPoint(std::string_view(descriptor.compute.entryPoint));
  VkPipelineShaderStageCreateInfo stage = {};
  stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  stage.module = module;
  stage.pName = entryPoint.c_str();

  VkComputePipelineCreateInfo pipelineInfo = {};
  pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
  pipelineInfo.stage = stage;
  pipelineInfo.layout = layout->layout;

  VkPipeline pipeline = VK_NULL_HANDLE;
  if (const VkResult result = impl.api->vkCreateComputePipelines(impl.device, VK_NULL_HANDLE, 1,
                                                                 &pipelineInfo, nullptr, &pipeline);
      result != VK_SUCCESS) {
    return GpuError{GpuErrorType::InvalidDescriptor,
                    std::format("vkCreateComputePipelines for '{}' failed with {}",
                                std::string_view(descriptor.label), VkResultToString(result))};
  }

  internal::SetSlot(
      impl.computePipelines, slotIndex,
      std::optional<Impl::ComputePipelineRecord>(Impl::ComputePipelineRecord{pipeline, layout}));
  return OkStatus();
}

void VulkanDevice::Impl::destroyComputePipelineSlot(uint32_t slotIndex) {
  if (Impl::ComputePipelineRecord* record = internal::FindRecord(computePipelines, slotIndex)) {
    if (record->pipeline != VK_NULL_HANDLE) {
      api->vkDestroyPipeline(device, record->pipeline, nullptr);
    }
    computePipelines[slotIndex].reset();  // Releases the retained pipeline layout.
  }
}

void VulkanDevice::onRetireBuffer(uint32_t slotIndex) {
  DONNER_VULKAN_DEVICE_ENTRY();
  impl_->discardPendingBufferWrites(slotIndex);
  if (impl_->mappingTable) {
    impl_->mappingTable->invalidateBuffer(slotIndex);
  }
}

void VulkanDevice::Impl::destroyResourceSlot(std::string_view resourceName, uint32_t slotIndex) {
  // Buffer slots also retain destinations used only by queued uploads, outside the public stream.
  if (resourceName == "buffer") {
    destroyBufferSlot(slotIndex);
  } else if (resourceName == "texture") {
    destroyTextureSlot(slotIndex);
  } else if (resourceName == "textureView") {
    destroyTextureViewSlot(slotIndex);
  } else if (resourceName == "sampler") {
    destroySamplerSlot(slotIndex);
  } else if (resourceName == "bindGroupLayout") {
    destroyBindGroupLayoutSlot(slotIndex);
  } else if (resourceName == "bindGroup") {
    destroyBindGroupSlot(slotIndex);
  } else if (resourceName == "pipelineLayout") {
    destroyPipelineLayoutSlot(slotIndex);
  } else if (resourceName == "shaderModule") {
    destroyShaderModuleSlot(slotIndex);
  } else if (resourceName == "renderPipeline") {
    destroyRenderPipelineSlot(slotIndex);
  } else if (resourceName == "computePipeline") {
    destroyComputePipelineSlot(slotIndex);
  }
}

void VulkanDevice::onDestroyResource(std::string_view resourceName, uint32_t slotIndex) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->executionUncertain || impl_->surfaceLifetimeUnproven()) {
    return;
  }
  Impl& impl = *impl_;
  impl.destroyResourceSlot(resourceName, slotIndex);
}

}  // namespace donner::gpu::vulkan
