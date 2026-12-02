#include "donner/gpu/RecordingDevice.h"

#include <charconv>
#include <format>
#include <initializer_list>
#include <string>
#include <string_view>

namespace donner::gpu {

namespace {

/// Formats a double deterministically: std::format's shortest round-trip representation is
/// locale-independent, unlike printf-family formatting which follows LC_NUMERIC.
std::string FormatDouble(double value) {
  return std::format("{}", value);
}

/// Appends an unsigned integer in base 10 without locale overhead.
void AppendUint(std::string& out, uint64_t value) {
  char buffer[24];
  const auto [ptr, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
  if (ec == std::errc{}) {
    out.append(buffer, static_cast<size_t>(ptr - buffer));
  }
}

/// Appends a signed integer in base 10 without locale overhead.
void AppendInt(std::string& out, int64_t value) {
  char buffer[24];
  const auto [ptr, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
  if (ec == std::errc{}) {
    out.append(buffer, static_cast<size_t>(ptr - buffer));
  }
}

/// One (flag, name) pair for bitmask serialization.
struct FlagName {
  uint32_t flag;          //!< Flag bit value.
  std::string_view name;  //!< Flag name.
};

/// Appends set flags joined by `|`, or `None` if no flags are set.
void AppendFlags(std::string& out, uint32_t value, std::initializer_list<FlagName> flagNames) {
  if (value == 0) {
    out += "None";
    return;
  }

  bool first = true;
  for (const FlagName& flagName : flagNames) {
    if ((value & flagName.flag) == flagName.flag) {
      if (!first) {
        out += '|';
      }
      out += flagName.name;
      first = false;
    }
  }
}

std::string_view TextureFormatName(TextureFormat value) {
  switch (value) {
    case TextureFormat::RGBA8Unorm: return "RGBA8Unorm";
    case TextureFormat::BGRA8Unorm: return "BGRA8Unorm";
    case TextureFormat::R8Unorm: return "R8Unorm";
    case TextureFormat::RGBA32Float: return "RGBA32Float";
  }
  return "Unknown";
}

void AppendTextureUsage(std::string& out, TextureUsage value) {
  AppendFlags(out, static_cast<uint32_t>(value),
              {{static_cast<uint32_t>(TextureUsage::RenderAttachment), "RenderAttachment"},
               {static_cast<uint32_t>(TextureUsage::Sampled), "Sampled"},
               {static_cast<uint32_t>(TextureUsage::CopySrc), "CopySrc"},
               {static_cast<uint32_t>(TextureUsage::CopyDst), "CopyDst"},
               {static_cast<uint32_t>(TextureUsage::StorageBinding), "StorageBinding"}});
}

void AppendBufferUsage(std::string& out, BufferUsage value) {
  AppendFlags(out, static_cast<uint32_t>(value),
              {{static_cast<uint32_t>(BufferUsage::Vertex), "Vertex"},
               {static_cast<uint32_t>(BufferUsage::Index), "Index"},
               {static_cast<uint32_t>(BufferUsage::Uniform), "Uniform"},
               {static_cast<uint32_t>(BufferUsage::Storage), "Storage"},
               {static_cast<uint32_t>(BufferUsage::CopySrc), "CopySrc"},
               {static_cast<uint32_t>(BufferUsage::CopyDst), "CopyDst"},
               {static_cast<uint32_t>(BufferUsage::MapRead), "MapRead"}});
}

void AppendShaderStage(std::string& out, ShaderStage value) {
  AppendFlags(out, static_cast<uint32_t>(value),
              {{static_cast<uint32_t>(ShaderStage::Vertex), "Vertex"},
               {static_cast<uint32_t>(ShaderStage::Fragment), "Fragment"},
               {static_cast<uint32_t>(ShaderStage::Compute), "Compute"}});
}

void AppendColorWriteMask(std::string& out, ColorWriteMask value) {
  AppendFlags(out, static_cast<uint32_t>(value),
              {{static_cast<uint32_t>(ColorWriteMask::Red), "Red"},
               {static_cast<uint32_t>(ColorWriteMask::Green), "Green"},
               {static_cast<uint32_t>(ColorWriteMask::Blue), "Blue"},
               {static_cast<uint32_t>(ColorWriteMask::Alpha), "Alpha"}});
}

std::string_view FilterModeName(FilterMode value) {
  switch (value) {
    case FilterMode::Nearest: return "Nearest";
    case FilterMode::Linear: return "Linear";
  }
  return "Unknown";
}

std::string_view AddressModeName(AddressMode value) {
  switch (value) {
    case AddressMode::ClampToEdge: return "ClampToEdge";
    case AddressMode::Repeat: return "Repeat";
  }
  return "Unknown";
}

std::string_view VertexFormatName(VertexFormat value) {
  switch (value) {
    case VertexFormat::Float32x2: return "Float32x2";
    case VertexFormat::Float32x4: return "Float32x4";
    case VertexFormat::Uint32: return "Uint32";
  }
  return "Unknown";
}

std::string_view VertexStepModeName(VertexStepMode value) {
  switch (value) {
    case VertexStepMode::Vertex: return "Vertex";
    case VertexStepMode::Instance: return "Instance";
  }
  return "Unknown";
}

std::string_view IndexFormatName(IndexFormat value) {
  switch (value) {
    case IndexFormat::Uint16: return "Uint16";
    case IndexFormat::Uint32: return "Uint32";
  }
  return "Unknown";
}

std::string_view PrimitiveTopologyName(PrimitiveTopology value) {
  switch (value) {
    case PrimitiveTopology::TriangleList: return "TriangleList";
    case PrimitiveTopology::TriangleStrip: return "TriangleStrip";
  }
  return "Unknown";
}

std::string_view CullModeName(CullMode value) {
  switch (value) {
    case CullMode::None: return "None";
    case CullMode::Back: return "Back";
  }
  return "Unknown";
}

std::string_view BlendFactorName(BlendFactor value) {
  switch (value) {
    case BlendFactor::Zero: return "Zero";
    case BlendFactor::One: return "One";
    case BlendFactor::SrcAlpha: return "SrcAlpha";
    case BlendFactor::OneMinusSrcAlpha: return "OneMinusSrcAlpha";
    case BlendFactor::OneMinusDstAlpha: return "OneMinusDstAlpha";
  }
  return "Unknown";
}

std::string_view BlendOperationName(BlendOperation value) {
  switch (value) {
    case BlendOperation::Add: return "Add";
    case BlendOperation::Max: return "Max";
  }
  return "Unknown";
}

std::string_view BindingTypeName(BindingType value) {
  switch (value) {
    case BindingType::UniformBuffer: return "UniformBuffer";
    case BindingType::ReadOnlyStorageBuffer: return "ReadOnlyStorageBuffer";
    case BindingType::SampledTexture2dFloat: return "SampledTexture2dFloat";
    case BindingType::FilteringSampler: return "FilteringSampler";
    case BindingType::WriteOnlyStorageTexture2d: return "WriteOnlyStorageTexture2d";
    case BindingType::SampledTexture2dUnfilterableFloat: return "SampledTexture2dUnfilterableFloat";
  }
  return "Unknown";
}

std::string_view LoadOpName(LoadOp value) {
  switch (value) {
    case LoadOp::Clear: return "Clear";
    case LoadOp::Load: return "Load";
  }
  return "Unknown";
}

std::string_view StoreOpName(StoreOp value) {
  switch (value) {
    case StoreOp::Store: return "Store";
    case StoreOp::Discard: return "Discard";
  }
  return "Unknown";
}

std::string_view ShaderSourceKindName(ShaderSourceKind value) {
  switch (value) {
    case ShaderSourceKind::Wgsl: return "Wgsl";
    case ShaderSourceKind::Msl: return "Msl";
    case ShaderSourceKind::Spirv: return "Spirv";
  }
  return "Unknown";
}

void AppendExtent2d(std::string& out, const Extent2d& value) {
  AppendUint(out, value.width);
  out += 'x';
  AppendUint(out, value.height);
}

void AppendOrigin2d(std::string& out, const Origin2d& value) {
  out += '(';
  AppendUint(out, value.x);
  out += ", ";
  AppendUint(out, value.y);
  out += ')';
}

void AppendWorkgroupSize(std::string& out, const WorkgroupSize& value) {
  AppendUint(out, value.x);
  out += 'x';
  AppendUint(out, value.y);
  out += 'x';
  AppendUint(out, value.z);
}

/// Quotes and escapes a label: `"`, `\`, and bytes outside the printable ASCII range are escaped
/// so labels cannot break the line-based format. The explicit range test avoids the
/// locale-dependent std::isprint.
std::string QuoteLabel(std::string_view label) {
  std::string result = "\"";
  for (const char ch : label) {
    const unsigned char byte = static_cast<unsigned char>(ch);
    if (ch == '"' || ch == '\\') {
      result += '\\';
      result += ch;
    } else if (byte >= 0x20 && byte < 0x7F) {
      result += ch;
    } else {
      result += std::format("\\x{:02x}", byte);
    }
  }
  result += '"';
  return result;
}

/// FNV-1a 64-bit hash of a byte payload, formatted as 16 hex digits. Content-sensitive but
/// compact, so recordings stay deterministic without dumping payload bytes.
std::string HashBytes(std::span<const uint8_t> data) {
  uint64_t hash = 14695981039346656037ull;
  for (const uint8_t byte : data) {
    hash ^= byte;
    hash *= 1099511628211ull;
  }
  return std::format("{:016x}", hash);
}

/// Formats a slot-based resource identifier, e.g. `buffer#0`.
std::string RefId(std::string_view resourceName, uint32_t slotIndex) {
  return std::format("{}#{}", resourceName, slotIndex);
}

/// Includes supplied shader facts while retaining the distinction between absent and empty.
void AppendShaderBufferBindings(
    std::string& out, const std::optional<std::vector<ShaderBufferBindingInfo>>& bindings) {
  if (!bindings) {
    return;
  }
  out += " bufferBindings=[";
  for (size_t index = 0; index < bindings->size(); ++index) {
    if (index > 0) {
      out += ' ';
    }
    const ShaderBufferBindingInfo& info = (*bindings)[index];
    out += "{entryPoint=";
    out += QuoteLabel(info.entryPoint);
    out += " stage=";
    AppendShaderStage(out, info.stage);
    out += " group=";
    AppendUint(out, info.group);
    out += " binding=";
    AppendUint(out, info.binding);
    out += " type=";
    out += BindingTypeName(info.type);
    out += " minSizeBytes=";
    AppendUint(out, info.minSizeBytes);
    out += " runtimeArrayStrideBytes=";
    AppendUint(out, info.runtimeArrayStrideBytes);
    out += '}';
  }
  out += ']';
}

/// Serializes the vertex buffer layout list of a pipeline descriptor.
void AppendVertexBufferLayouts(std::string& out, const std::vector<VertexBufferLayout>& buffers) {
  out += "buffers=[";
  for (size_t i = 0; i < buffers.size(); ++i) {
    if (i > 0) {
      out += ' ';
    }
    const VertexBufferLayout& layout = buffers[i];
    out += "{strideBytes=";
    AppendUint(out, layout.strideBytes);
    out += " stepMode=";
    out += VertexStepModeName(layout.stepMode);
    out += " attributes=[";
    for (size_t j = 0; j < layout.attributes.size(); ++j) {
      if (j > 0) {
        out += ' ';
      }
      const VertexAttribute& attribute = layout.attributes[j];
      out += "{format=";
      out += VertexFormatName(attribute.format);
      out += " offsetBytes=";
      AppendUint(out, attribute.offsetBytes);
      out += " shaderLocation=";
      AppendUint(out, attribute.shaderLocation);
      out += '}';
    }
    out += "]}";
  }
  out += ']';
}

/// Serializes a blend component, e.g. `{srcFactor=One dstFactor=OneMinusSrcAlpha operation=Add}`.
void AppendBlendComponent(std::string& out, const BlendComponent& component) {
  out += "{srcFactor=";
  out += BlendFactorName(component.srcFactor);
  out += " dstFactor=";
  out += BlendFactorName(component.dstFactor);
  out += " operation=";
  out += BlendOperationName(component.operation);
  out += '}';
}

/// Serializes one recorded command as a single line (no indentation or newline).
struct CommandSerializer {
  std::string& out;  //!< Destination buffer.

  void operator()(const BeginRenderPassCommand& command) {
    out += "beginRenderPass label=";
    out += QuoteLabel(command.descriptor.label);
    out += " colorAttachments=[";
    const std::vector<RenderPassColorAttachment>& attachments = command.descriptor.colorAttachments;
    for (size_t i = 0; i < attachments.size(); ++i) {
      if (i > 0) {
        out += ' ';
      }
      const RenderPassColorAttachment& attachment = attachments[i];
      out += "{view=";
      out += RefId(TextureViewTag::kName, attachment.view.slotIndex());
      out += " loadOp=";
      out += LoadOpName(attachment.loadOp);
      out += " storeOp=";
      out += StoreOpName(attachment.storeOp);
      out += " clearColor=(";
      out += FormatDouble(attachment.clearColor[0]);
      out += ' ';
      out += FormatDouble(attachment.clearColor[1]);
      out += ' ';
      out += FormatDouble(attachment.clearColor[2]);
      out += ' ';
      out += FormatDouble(attachment.clearColor[3]);
      out += ")}";
    }
    out += ']';
  }
  void operator()(const SetPipelineCommand& command) {
    out += "setPipeline ";
    out += RefId(RenderPipelineTag::kName, command.pipelineId.slotIndex);
  }
  void operator()(const BeginComputePassCommand& command) {
    out += "beginComputePass label=";
    out += QuoteLabel(command.descriptor.label);
  }
  void operator()(const SetComputePipelineCommand& command) {
    out += "setComputePipeline ";
    out += RefId(ComputePipelineTag::kName, command.pipelineId.slotIndex);
  }
  void operator()(const DispatchWorkgroupsCommand& command) {
    out += "dispatchWorkgroups x=";
    AppendUint(out, command.workgroupCountX);
    out += " y=";
    AppendUint(out, command.workgroupCountY);
    out += " z=";
    AppendUint(out, command.workgroupCountZ);
  }
  void operator()(const EndComputePassCommand&) { out += "endComputePass"; }
  void operator()(const SetBindGroupCommand& command) {
    out += "setBindGroup index=";
    AppendUint(out, command.index);
    out += " bindGroup=";
    out += RefId(BindGroupTag::kName, command.bindGroupId.slotIndex);
  }
  void operator()(const SetVertexBufferCommand& command) {
    out += "setVertexBuffer slot=";
    AppendUint(out, command.slot);
    out += " buffer=";
    out += RefId(BufferTag::kName, command.bufferId.slotIndex);
    out += " offsetBytes=";
    AppendUint(out, command.offsetBytes);
  }
  void operator()(const SetIndexBufferCommand& command) {
    out += "setIndexBuffer buffer=";
    out += RefId(BufferTag::kName, command.bufferId.slotIndex);
    out += " format=";
    out += IndexFormatName(command.format);
    out += " offsetBytes=";
    AppendUint(out, command.offsetBytes);
  }
  void operator()(const SetScissorRectCommand& command) {
    out += "setScissorRect x=";
    AppendUint(out, command.x);
    out += " y=";
    AppendUint(out, command.y);
    out += " width=";
    AppendUint(out, command.width);
    out += " height=";
    AppendUint(out, command.height);
  }
  void operator()(const SetViewportCommand& command) {
    out += "setViewport x=";
    out += FormatDouble(command.x);
    out += " y=";
    out += FormatDouble(command.y);
    out += " width=";
    out += FormatDouble(command.width);
    out += " height=";
    out += FormatDouble(command.height);
    out += " minDepth=";
    out += FormatDouble(command.minDepth);
    out += " maxDepth=";
    out += FormatDouble(command.maxDepth);
  }
  void operator()(const DrawCommand& command) {
    out += "draw vertexCount=";
    AppendUint(out, command.vertexCount);
    out += " instanceCount=";
    AppendUint(out, command.instanceCount);
    out += " firstVertex=";
    AppendUint(out, command.firstVertex);
    out += " firstInstance=";
    AppendUint(out, command.firstInstance);
  }
  void operator()(const DrawIndexedCommand& command) {
    out += "drawIndexed indexCount=";
    AppendUint(out, command.indexCount);
    out += " instanceCount=";
    AppendUint(out, command.instanceCount);
    out += " firstIndex=";
    AppendUint(out, command.firstIndex);
    out += " baseVertex=";
    AppendInt(out, command.baseVertex);
    out += " firstInstance=";
    AppendUint(out, command.firstInstance);
  }
  void operator()(const EndRenderPassCommand&) { out += "endRenderPass"; }
  void operator()(const CopyTextureToBufferCommand& command) {
    out += "copyTextureToBuffer texture=";
    out += RefId(TextureTag::kName, command.textureId.slotIndex);
    out += " buffer=";
    out += RefId(BufferTag::kName, command.bufferId.slotIndex);
    out += " offsetBytes=";
    AppendUint(out, command.layout.offsetBytes);
    out += " bytesPerRow=";
    AppendUint(out, command.layout.bytesPerRow);
    out += " rowsPerImage=";
    AppendUint(out, command.layout.rowsPerImage);
    out += " copySize=";
    AppendExtent2d(out, command.copySize);
  }
  void operator()(const CopyTextureToTextureCommand& command) {
    // The origins are serialized unconditionally, including the (0, 0) default: a stream is read
    // to tell two recordings apart, and a field that disappears when it holds its default makes
    // a whole-rect copy and a copy that was deliberately reset to the origin look identical.
    out += "copyTextureToTexture src=";
    out += RefId(TextureTag::kName, command.textureSrcId.slotIndex);
    out += " srcOrigin=";
    AppendOrigin2d(out, command.sourceOrigin);
    out += " dst=";
    out += RefId(TextureTag::kName, command.textureDstId.slotIndex);
    out += " dstOrigin=";
    AppendOrigin2d(out, command.destinationOrigin);
    out += " copySize=";
    AppendExtent2d(out, command.copySize);
  }
};

}  // namespace

std::string RecordingDevice::serialize() const {
  const auto exclusiveUseScope = enterExclusiveUse("RecordingDevice", __func__);
  std::string result;
  for (const std::string& line : lines_) {
    result += line;
    result += '\n';
  }
  return result;
}

Status RecordingDevice::onCreateBuffer(uint32_t slotIndex, const BufferDescriptor& descriptor) {
  std::string out = "createBuffer ";
  out += RefId(BufferTag::kName, slotIndex);
  out += " label=";
  out += QuoteLabel(descriptor.label);
  out += " byteSize=";
  AppendUint(out, descriptor.byteSize);
  out += " usage=";
  AppendBufferUsage(out, descriptor.usage);
  lines_.push_back(std::move(out));
  return OkStatus();
}

Status RecordingDevice::onCreateTexture(uint32_t slotIndex, const TextureDescriptor& descriptor) {
  std::string out = "createTexture ";
  out += RefId(TextureTag::kName, slotIndex);
  out += " label=";
  out += QuoteLabel(descriptor.label);
  out += " size=";
  AppendExtent2d(out, descriptor.size);
  out += " format=";
  out += TextureFormatName(descriptor.format);
  out += " usage=";
  AppendTextureUsage(out, descriptor.usage);
  out += " sampleCount=";
  AppendUint(out, descriptor.sampleCount);
  lines_.push_back(std::move(out));
  return OkStatus();
}

Status RecordingDevice::onCreateTextureView(uint32_t slotIndex, uint32_t textureSlotIndex,
                                            const TextureViewDescriptor& descriptor) {
  std::string out = "createTextureView ";
  out += RefId(TextureViewTag::kName, slotIndex);
  out += " label=";
  out += QuoteLabel(descriptor.label);
  out += " texture=";
  out += RefId(TextureTag::kName, textureSlotIndex);
  lines_.push_back(std::move(out));
  return OkStatus();
}

Status RecordingDevice::onCreateSampler(uint32_t slotIndex, const SamplerDescriptor& descriptor) {
  std::string out = "createSampler ";
  out += RefId(SamplerTag::kName, slotIndex);
  out += " label=";
  out += QuoteLabel(descriptor.label);
  out += " magFilter=";
  out += FilterModeName(descriptor.magFilter);
  out += " minFilter=";
  out += FilterModeName(descriptor.minFilter);
  out += " addressModeU=";
  out += AddressModeName(descriptor.addressModeU);
  out += " addressModeV=";
  out += AddressModeName(descriptor.addressModeV);
  lines_.push_back(std::move(out));
  return OkStatus();
}

Status RecordingDevice::onCreateBindGroupLayout(uint32_t slotIndex,
                                                const BindGroupLayoutDescriptor& descriptor) {
  std::string out = "createBindGroupLayout ";
  out += RefId(BindGroupLayoutTag::kName, slotIndex);
  out += " label=";
  out += QuoteLabel(descriptor.label);
  out += " entries=[";
  for (size_t i = 0; i < descriptor.entries.size(); ++i) {
    if (i > 0) {
      out += ' ';
    }
    const BindGroupLayoutEntry& entry = descriptor.entries[i];
    out += "{binding=";
    AppendUint(out, entry.binding);
    out += " visibility=";
    AppendShaderStage(out, entry.visibility);
    out += " type=";
    out += BindingTypeName(entry.type);
    if (entry.type == BindingType::WriteOnlyStorageTexture2d) {
      out += " storageTextureFormat=";
      out += TextureFormatName(entry.storageTextureFormat);
    }
    out += '}';
  }
  out += ']';
  lines_.push_back(std::move(out));
  return OkStatus();
}

Status RecordingDevice::onCreateBindGroup(uint32_t slotIndex,
                                          const BindGroupDescriptor& descriptor) {
  std::string out = "createBindGroup ";
  out += RefId(BindGroupTag::kName, slotIndex);
  out += " label=";
  out += QuoteLabel(descriptor.label);
  out += " layout=";
  out += RefId(BindGroupLayoutTag::kName, descriptor.layout.slotIndex());
  out += " entries=[";
  for (size_t i = 0; i < descriptor.entries.size(); ++i) {
    if (i > 0) {
      out += ' ';
    }
    const BindGroupEntry& entry = descriptor.entries[i];
    out += "{binding=";
    AppendUint(out, entry.binding);
    out += ' ';
    if (const BufferBinding* bufferBinding = std::get_if<BufferBinding>(&entry.resource)) {
      out += "buffer=";
      out += RefId(BufferTag::kName, bufferBinding->buffer.slotIndex());
      out += " offsetBytes=";
      AppendUint(out, bufferBinding->offsetBytes);
      out += " sizeBytes=";
      AppendUint(out, bufferBinding->sizeBytes);
    } else if (const TextureViewBinding* viewBinding =
                   std::get_if<TextureViewBinding>(&entry.resource)) {
      out += "textureView=";
      out += RefId(TextureViewTag::kName, viewBinding->view.slotIndex());
    } else if (const SamplerBinding* samplerBinding =
                   std::get_if<SamplerBinding>(&entry.resource)) {
      out += "sampler=";
      out += RefId(SamplerTag::kName, samplerBinding->sampler.slotIndex());
    }
    out += '}';
  }
  out += ']';
  lines_.push_back(std::move(out));
  return OkStatus();
}

Status RecordingDevice::onCreatePipelineLayout(uint32_t slotIndex,
                                               const PipelineLayoutDescriptor& descriptor) {
  std::string out = "createPipelineLayout ";
  out += RefId(PipelineLayoutTag::kName, slotIndex);
  out += " label=";
  out += QuoteLabel(descriptor.label);
  out += " bindGroupLayouts=[";
  for (size_t i = 0; i < descriptor.bindGroupLayouts.size(); ++i) {
    if (i > 0) {
      out += ' ';
    }
    out += RefId(BindGroupLayoutTag::kName, descriptor.bindGroupLayouts[i].slotIndex());
  }
  out += ']';
  lines_.push_back(std::move(out));
  return OkStatus();
}

Status RecordingDevice::onCreateShaderModule(uint32_t slotIndex,
                                             const ShaderModuleDescriptor& descriptor) {
  std::string out = "createShaderModule ";
  out += RefId(ShaderModuleTag::kName, slotIndex);
  out += " label=";
  out += QuoteLabel(descriptor.label);
  out += " sourceKind=";
  out += ShaderSourceKindName(descriptor.sourceKind);
  if (descriptor.sourceKind == ShaderSourceKind::Spirv) {
    // Binary kinds record word count + content hash, mirroring the sourceBytes/sourceHash format
    // below. Words are hashed as their in-memory bytes; all supported targets are little-endian.
    out += " spirvWords=";
    AppendUint(out, descriptor.spirvWords.size());
    out += " spirvHash=";
    out += HashBytes(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(descriptor.spirvWords.data()),
                                 descriptor.spirvWords.size() * sizeof(uint32_t)));
  } else {
    const std::string_view source(descriptor.sourceText);
    out += " sourceBytes=";
    AppendUint(out, source.size());
    out += " sourceHash=";
    out += HashBytes(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(source.data()), source.size()));
  }
  if (!descriptor.computeEntryPoints.empty()) {
    out += " computeEntryPoints=[";
    for (size_t i = 0; i < descriptor.computeEntryPoints.size(); ++i) {
      if (i > 0) {
        out += ' ';
      }
      const ComputeEntryPointInfo& entryPoint = descriptor.computeEntryPoints[i];
      out += '{';
      out += QuoteLabel(entryPoint.name);
      out += ' ';
      AppendWorkgroupSize(out, entryPoint.workgroupSize);
      out += '}';
    }
    out += ']';
  }
  AppendShaderBufferBindings(out, descriptor.bufferBindings);
  lines_.push_back(std::move(out));
  return OkStatus();
}

Status RecordingDevice::onCreateRenderPipeline(uint32_t slotIndex,
                                               const RenderPipelineDescriptor& descriptor) {
  std::string out = "createRenderPipeline ";
  out += RefId(RenderPipelineTag::kName, slotIndex);
  out += " label=";
  out += QuoteLabel(descriptor.label);
  out += " layout=";
  out += RefId(PipelineLayoutTag::kName, descriptor.layout.slotIndex());

  out += " vertex={module=";
  out += RefId(ShaderModuleTag::kName, descriptor.vertex.module.slotIndex());
  out += " entryPoint=";
  out += QuoteLabel(descriptor.vertex.entryPoint);
  out += ' ';
  AppendVertexBufferLayouts(out, descriptor.vertex.buffers);
  out += '}';

  out += " fragment={module=";
  out += RefId(ShaderModuleTag::kName, descriptor.fragment.module.slotIndex());
  out += " entryPoint=";
  out += QuoteLabel(descriptor.fragment.entryPoint);
  out += " targets=[";
  for (size_t i = 0; i < descriptor.fragment.targets.size(); ++i) {
    if (i > 0) {
      out += ' ';
    }
    const ColorTargetState& target = descriptor.fragment.targets[i];
    out += "{format=";
    out += TextureFormatName(target.format);
    out += " blend=";
    if (target.blend) {
      out += "{color=";
      AppendBlendComponent(out, target.blend->color);
      out += " alpha=";
      AppendBlendComponent(out, target.blend->alpha);
      out += '}';
    } else {
      out += "none";
    }
    out += " writeMask=";
    AppendColorWriteMask(out, target.writeMask);
    out += '}';
  }
  out += "]}";

  out += " topology=";
  out += PrimitiveTopologyName(descriptor.topology);
  out += " cullMode=";
  out += CullModeName(descriptor.cullMode);
  out += " multisampleCount=";
  AppendUint(out, descriptor.multisampleCount);
  lines_.push_back(std::move(out));
  return OkStatus();
}

Status RecordingDevice::onCreateComputePipeline(uint32_t slotIndex,
                                                const ComputePipelineDescriptor& descriptor) {
  std::string out = "createComputePipeline ";
  out += RefId(ComputePipelineTag::kName, slotIndex);
  out += " label=";
  out += QuoteLabel(descriptor.label);
  out += " layout=";
  out += RefId(PipelineLayoutTag::kName, descriptor.layout.slotIndex());
  out += " compute={module=";
  out += RefId(ShaderModuleTag::kName, descriptor.compute.module.slotIndex());
  out += " entryPoint=";
  out += QuoteLabel(descriptor.compute.entryPoint);
  out += "} workgroupSize=";
  AppendWorkgroupSize(out, descriptor.workgroupSize);
  lines_.push_back(std::move(out));
  return OkStatus();
}

void RecordingDevice::onDestroyResource(std::string_view resourceName, uint32_t slotIndex) {
  lines_.push_back("destroy " + RefId(resourceName, slotIndex));
}

Status RecordingDevice::onWriteBuffer(uint32_t slotIndex, uint64_t offsetBytes,
                                      std::span<const uint8_t> data) {
  std::string out = "writeBuffer ";
  out += RefId(BufferTag::kName, slotIndex);
  out += " offsetBytes=";
  AppendUint(out, offsetBytes);
  out += " byteCount=";
  AppendUint(out, data.size());
  out += " dataHash=";
  out += HashBytes(data);
  lines_.push_back(std::move(out));
  return OkStatus();
}

Status RecordingDevice::onWriteTexture(uint32_t slotIndex, std::span<const uint8_t> data,
                                       const TexelCopyBufferLayout& dataLayout,
                                       const Extent2d& writeSize,
                                       const Origin2d& destinationOrigin) {
  // The origin is serialized unconditionally, including the (0, 0) default: a stream is read to
  // tell two recordings apart, and a field that disappears when it holds its default makes a
  // whole-texture upload and one deliberately reset to the origin look identical.
  std::string out = "writeTexture ";
  out += RefId(TextureTag::kName, slotIndex);
  out += " offsetBytes=";
  AppendUint(out, dataLayout.offsetBytes);
  out += " bytesPerRow=";
  AppendUint(out, dataLayout.bytesPerRow);
  out += " rowsPerImage=";
  AppendUint(out, dataLayout.rowsPerImage);
  out += " writeSize=";
  AppendExtent2d(out, writeSize);
  out += " origin=";
  AppendOrigin2d(out, destinationOrigin);
  out += " byteCount=";
  AppendUint(out, data.size());
  out += " dataHash=";
  out += HashBytes(data);
  lines_.push_back(std::move(out));
  return OkStatus();
}

Status RecordingDevice::onSubmit(uint64_t submissionSerial,
                                 std::span<const SubmittedCommandBuffer> commandBuffers) {
  std::string out = "submit serial=";
  AppendUint(out, submissionSerial);
  out += " commandBufferCount=";
  AppendUint(out, commandBuffers.size());
  lines_.push_back(std::move(out));

  for (const SubmittedCommandBuffer& commandBuffer : commandBuffers) {
    std::string bufferLine = "  ";
    bufferLine += RefId(CommandBufferTag::kName, commandBuffer.slotIndex);
    bufferLine += " commandCount=";
    AppendUint(bufferLine, commandBuffer.commands.size());
    lines_.push_back(std::move(bufferLine));

    for (const Command& command : commandBuffer.commands) {
      std::string commandLine = "    ";
      std::visit(CommandSerializer{commandLine}, command);
      lines_.push_back(std::move(commandLine));
    }
  }
  return OkStatus();
}

}  // namespace donner::gpu
