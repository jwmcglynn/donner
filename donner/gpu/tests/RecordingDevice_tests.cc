/// @file
/// Recording backend tests: submission serials, deterministic serialization, and the golden
/// capture of a representative command stream.

#include "donner/gpu/RecordingDevice.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "donner/gpu/CommandEncoder.h"
#include "donner/gpu/DeviceObserver.h"
#include "donner/gpu/tests/GpuTestUtils.h"

using testing::Eq;
using testing::HasSubstr;

namespace donner::gpu {
namespace {

std::vector<uint8_t> MakeBytes(size_t count) {
  std::vector<uint8_t> bytes(count);
  for (size_t i = 0; i < count; ++i) {
    bytes[i] = static_cast<uint8_t>(i & 0xFF);
  }
  return bytes;
}

/// Backend fake whose submissions always fail, proving that a rejected submission does not
/// consume a serial.
class FailingSubmitDevice : public Device {
public:
  uint64_t completedSerial() const override { return lastSubmittedSerial(); }

protected:
  Status onCreateBuffer(uint32_t, const BufferDescriptor&) override { return OkStatus(); }
  Status onCreateTexture(uint32_t, const TextureDescriptor&) override { return OkStatus(); }
  Status onCreateTextureView(uint32_t, uint32_t, const TextureViewDescriptor&) override {
    return OkStatus();
  }
  Status onCreateSampler(uint32_t, const SamplerDescriptor&) override { return OkStatus(); }
  Status onCreateBindGroupLayout(uint32_t, const BindGroupLayoutDescriptor&) override {
    return OkStatus();
  }
  Status onCreateBindGroup(uint32_t, const BindGroupDescriptor&) override { return OkStatus(); }
  Status onCreatePipelineLayout(uint32_t, const PipelineLayoutDescriptor&) override {
    return OkStatus();
  }
  Status onCreateShaderModule(uint32_t, const ShaderModuleDescriptor&) override {
    return OkStatus();
  }
  Status onCreateRenderPipeline(uint32_t, const RenderPipelineDescriptor&) override {
    return OkStatus();
  }
  Status onCreateComputePipeline(uint32_t, const ComputePipelineDescriptor&) override {
    return OkStatus();
  }
  void onDestroyResource(std::string_view, uint32_t) override {}
  Status onWriteBuffer(uint32_t, uint64_t, std::span<const uint8_t>) override { return OkStatus(); }
  Status onWriteTexture(uint32_t, std::span<const uint8_t>, const TexelCopyBufferLayout&,
                        const Extent2d&, const Origin2d&) override {
    return OkStatus();
  }
  Status onSubmit(uint64_t, std::span<const SubmittedCommandBuffer>) override {
    return GpuError{GpuErrorType::InvalidState, "backend rejected the submission"};
  }
};

/// Records the representative solid-fill stream: every resource creation, queue write, a full
/// render pass, a readback copy, a destroy, and a submission, followed by the RAII teardown of
/// every remaining handle in reverse declaration order as the locals go out of scope.
void RecordRepresentativeStream(RecordingDevice& device) {
  const Texture target = GetResultOrFail(device.createTexture(
      TextureDescriptor{"target", Extent2d{4, 4}, TextureFormat::RGBA8Unorm,
                        TextureUsage::RenderAttachment | TextureUsage::CopySrc}));
  const TextureView targetView =
      GetResultOrFail(device.createTextureView(target, TextureViewDescriptor{"targetView"}));
  const Texture image = GetResultOrFail(
      device.createTexture(TextureDescriptor{"image", Extent2d{4, 4}, TextureFormat::RGBA8Unorm,
                                             TextureUsage::Sampled | TextureUsage::CopyDst}));
  const Sampler linearSampler [[maybe_unused]] = GetResultOrFail(
      device.createSampler(SamplerDescriptor{"linearClamp", FilterMode::Linear, FilterMode::Linear,
                                             AddressMode::ClampToEdge, AddressMode::ClampToEdge}));

  const Buffer vertexBuffer = GetResultOrFail(device.createBuffer(
      BufferDescriptor{"vertices", 48, BufferUsage::Vertex | BufferUsage::CopyDst}));
  const Buffer uniformBuffer = GetResultOrFail(device.createBuffer(
      BufferDescriptor{"uniforms", 16, BufferUsage::Uniform | BufferUsage::CopyDst}));
  const Buffer readbackBuffer = GetResultOrFail(device.createBuffer(
      BufferDescriptor{"readback", 1024, BufferUsage::CopyDst | BufferUsage::MapRead}));
  Buffer scratchBuffer =
      GetResultOrFail(device.createBuffer(BufferDescriptor{"scratch", 8, BufferUsage::CopySrc}));

  const BindGroupLayout bindGroupLayout =
      GetResultOrFail(device.createBindGroupLayout(BindGroupLayoutDescriptor{
          "solidBindings",
          {BindGroupLayoutEntry{0, ShaderStage::Vertex | ShaderStage::Fragment,
                                BindingType::UniformBuffer}}}));
  const PipelineLayout pipelineLayout = GetResultOrFail(
      device.createPipelineLayout(PipelineLayoutDescriptor{"solidLayout", {bindGroupLayout}}));
  const BindGroup bindGroup = GetResultOrFail(device.createBindGroup(BindGroupDescriptor{
      "solidUniforms", bindGroupLayout, {BindGroupEntry{0, BufferBinding{uniformBuffer, 0, 16}}}}));
  const ShaderModule shader = GetResultOrFail(device.createShaderModule(ShaderModuleDescriptor{
      "solidFill", "@vertex fn vsMain() {}\n@fragment fn fsMain() {}", ShaderSourceKind::Wgsl}));

  const RenderPipeline pipeline =
      GetResultOrFail(device.createRenderPipeline(RenderPipelineDescriptor{
          "solid", pipelineLayout,
          VertexState{
              shader,
              "vsMain",
              {VertexBufferLayout{
                  8, VertexStepMode::Vertex, {VertexAttribute{VertexFormat::Float32x2, 0, 0}}}}},
          FragmentState{
              shader,
              "fsMain",
              {ColorTargetState{
                  TextureFormat::RGBA8Unorm,
                  BlendState{BlendComponent{BlendFactor::One, BlendFactor::OneMinusSrcAlpha,
                                            BlendOperation::Add},
                             BlendComponent{BlendFactor::One, BlendFactor::OneMinusSrcAlpha,
                                            BlendOperation::Add}}}}},
          PrimitiveTopology::TriangleList, CullMode::None}));

  EXPECT_THAT(device.writeBuffer(vertexBuffer, 0, MakeBytes(48)), IsOk());
  EXPECT_THAT(device.writeBuffer(uniformBuffer, 0, MakeBytes(16)), IsOk());
  EXPECT_THAT(device.writeTexture(image, MakeBytes(3 * 256 + 16), TexelCopyBufferLayout{0, 256, 4},
                                  Extent2d{4, 4}),
              IsOk());
  EXPECT_THAT(device.destroyBuffer(std::move(scratchBuffer)), IsOk());

  std::unique_ptr<CommandEncoder> encoder = GetResultOrFail(device.createCommandEncoder());
  RenderPassEncoder* pass = GetResultOrFail(encoder->beginRenderPass(RenderPassDescriptor{
      "mainPass",
      {RenderPassColorAttachment{targetView, LoadOp::Clear, StoreOp::Store, {0, 0, 0.5, 1}}}}));
  ASSERT_NE(pass, nullptr);
  EXPECT_THAT(pass->setPipeline(pipeline), IsOk());
  EXPECT_THAT(pass->setBindGroup(0, bindGroup), IsOk());
  EXPECT_THAT(pass->setVertexBuffer(0, vertexBuffer), IsOk());
  EXPECT_THAT(pass->setScissorRect(0, 0, 4, 4), IsOk());
  EXPECT_THAT(pass->setViewport(0, 0, 4, 4, 0, 1), IsOk());
  EXPECT_THAT(pass->draw(6), IsOk());
  EXPECT_THAT(pass->end(), IsOk());
  EXPECT_THAT(encoder->copyTextureToBuffer(TexelCopyTextureInfo{target}, readbackBuffer,
                                           TexelCopyBufferLayout{0, 256, 4}, Extent2d{4, 4}),
              IsOk());

  auto commandBuffer = encoder->finish();
  ASSERT_THAT(commandBuffer, HasResult());
  EXPECT_THAT(device.submit(std::move(commandBuffer).result()), HasResult());
}

TEST(RecordingDeviceTests, DefaultShaderRepresentationIsWgsl) {
  RecordingDevice device;
  const Device& runtime = device;
  EXPECT_EQ(runtime.shaderSourceKind(), ShaderSourceKind::Wgsl);
}

TEST(RecordingDeviceTests, SubmissionSerialsStrictlyIncreaseAndComplete) {
  RecordingDevice device;
  EXPECT_THAT(device.lastSubmittedSerial(), Eq(0u));
  EXPECT_THAT(device.completedSerial(), Eq(0u));

  uint64_t previousSerial = 0;
  for (int i = 0; i < 3; ++i) {
    std::unique_ptr<CommandEncoder> encoder = GetResultOrFail(device.createCommandEncoder());
    auto commandBuffer = encoder->finish();
    ASSERT_THAT(commandBuffer, HasResult());

    auto serial = device.submit(std::move(commandBuffer).result());
    ASSERT_THAT(serial, HasResult());
    EXPECT_THAT(serial.result(), Eq(previousSerial + 1));
    previousSerial = serial.result();

    EXPECT_THAT(device.lastSubmittedSerial(), Eq(previousSerial));
    EXPECT_THAT(device.completedSerial(), Eq(previousSerial));
  }
}

TEST(RecordingDeviceTests, FailedBackendSubmitDoesNotBurnSerial) {
  FailingSubmitDevice device;
  std::unique_ptr<CommandEncoder> encoder = GetResultOrFail(device.createCommandEncoder());
  auto commandBuffer = encoder->finish();
  ASSERT_THAT(commandBuffer, HasResult());

  EXPECT_THAT(device.submit(std::move(commandBuffer).result()),
              IsGpuErrorWithMessage(GpuErrorType::InvalidState,
                                    HasSubstr("backend rejected the submission")));

  // The rejected submission must not consume a serial: completion waiters would otherwise treat
  // the failed work as finished.
  EXPECT_THAT(device.lastSubmittedSerial(), Eq(0u));
  EXPECT_THAT(device.completedSerial(), Eq(0u));
}

TEST(RecordingDeviceTests, IdenticalStreamsSerializeByteIdentically) {
  RecordingDevice first;
  RecordingDevice second;
  RecordRepresentativeStream(first);
  RecordRepresentativeStream(second);

  EXPECT_THAT(first.serialize(), Eq(second.serialize()));
}

TEST(RecordingDeviceTests, RepeatedStreamOnOneDeviceAppendsIdenticalCapture) {
  RecordingDevice device;
  RecordRepresentativeStream(device);
  const std::string once = device.serialize();

  // Serials and slots keep advancing, so run a fresh device to compare the repeat.
  RecordingDevice repeatDevice;
  RecordRepresentativeStream(repeatDevice);
  EXPECT_THAT(repeatDevice.serialize(), Eq(once));
}

TEST(RecordingDeviceTests, GoldenSerializationOfRepresentativeStream) {
  RecordingDevice device;
  RecordRepresentativeStream(device);

  // clang-format off
  const std::string kExpected =
      R"(createTexture texture#0 label="target" size=4x4 format=RGBA8Unorm usage=RenderAttachment|CopySrc sampleCount=1
createTextureView textureView#0 label="targetView" texture=texture#0
createTexture texture#1 label="image" size=4x4 format=RGBA8Unorm usage=Sampled|CopyDst sampleCount=1
createSampler sampler#0 label="linearClamp" magFilter=Linear minFilter=Linear addressModeU=ClampToEdge addressModeV=ClampToEdge
createBuffer buffer#0 label="vertices" byteSize=48 usage=Vertex|CopyDst
createBuffer buffer#1 label="uniforms" byteSize=16 usage=Uniform|CopyDst
createBuffer buffer#2 label="readback" byteSize=1024 usage=CopyDst|MapRead
createBuffer buffer#3 label="scratch" byteSize=8 usage=CopySrc
createBindGroupLayout bindGroupLayout#0 label="solidBindings" entries=[{binding=0 visibility=Vertex|Fragment type=UniformBuffer}]
createPipelineLayout pipelineLayout#0 label="solidLayout" bindGroupLayouts=[bindGroupLayout#0]
createBindGroup bindGroup#0 label="solidUniforms" layout=bindGroupLayout#0 entries=[{binding=0 buffer=buffer#1 offsetBytes=0 sizeBytes=16}]
createShaderModule shaderModule#0 label="solidFill" sourceKind=Wgsl sourceBytes=47 sourceHash=b5b881c1bdd08531
createRenderPipeline renderPipeline#0 label="solid" layout=pipelineLayout#0 vertex={module=shaderModule#0 entryPoint="vsMain" buffers=[{strideBytes=8 stepMode=Vertex attributes=[{format=Float32x2 offsetBytes=0 shaderLocation=0}]}]} fragment={module=shaderModule#0 entryPoint="fsMain" targets=[{format=RGBA8Unorm blend={color={srcFactor=One dstFactor=OneMinusSrcAlpha operation=Add} alpha={srcFactor=One dstFactor=OneMinusSrcAlpha operation=Add}} writeMask=Red|Green|Blue|Alpha}]} topology=TriangleList cullMode=None multisampleCount=1
writeBuffer buffer#0 offsetBytes=0 byteCount=48 dataHash=dd7a5e9540df1b95
writeBuffer buffer#1 offsetBytes=0 byteCount=16 dataHash=7c84dc9477851775
writeTexture texture#1 offsetBytes=0 bytesPerRow=256 rowsPerImage=4 writeSize=4x4 origin=(0, 0) byteCount=784 dataHash=aaaef608c2729075
destroy buffer#3
submit serial=1 commandBufferCount=1
  commandBuffer#0 commandCount=9
    beginRenderPass label="mainPass" colorAttachments=[{view=textureView#0 loadOp=Clear storeOp=Store clearColor=(0 0 0.5 1)}]
    setPipeline renderPipeline#0
    setBindGroup index=0 bindGroup=bindGroup#0
    setVertexBuffer slot=0 buffer=buffer#0 offsetBytes=0
    setScissorRect x=0 y=0 width=4 height=4
    setViewport x=0 y=0 width=4 height=4 minDepth=0 maxDepth=1
    draw vertexCount=6 instanceCount=1 firstVertex=0 firstInstance=0
    endRenderPass
    copyTextureToBuffer texture=texture#0 buffer=buffer#2 offsetBytes=0 bytesPerRow=256 rowsPerImage=4 copySize=4x4
destroy renderPipeline#0
destroy shaderModule#0
destroy bindGroup#0
destroy pipelineLayout#0
destroy bindGroupLayout#0
destroy buffer#2
destroy buffer#1
destroy buffer#0
destroy sampler#0
destroy texture#1
destroy textureView#0
destroy texture#0
)";
  // clang-format on

  EXPECT_THAT(device.serialize(), Eq(kExpected));
}

TEST(RecordingDeviceTests, IndexedDrawSerializesBindingAndDrawParameters) {
  RecordingDevice device;
  const Texture target = GetResultOrFail(device.createTexture(TextureDescriptor{
      "target", Extent2d{4, 4}, TextureFormat::RGBA8Unorm, TextureUsage::RenderAttachment}));
  const TextureView view =
      GetResultOrFail(device.createTextureView(target, TextureViewDescriptor{"targetView"}));
  const Buffer vertices =
      GetResultOrFail(device.createBuffer(BufferDescriptor{"vertices", 48, BufferUsage::Vertex}));
  const Buffer indices =
      GetResultOrFail(device.createBuffer(BufferDescriptor{"indices", 32, BufferUsage::Index}));
  const PipelineLayout layout =
      GetResultOrFail(device.createPipelineLayout(PipelineLayoutDescriptor{"empty", {}}));
  const ShaderModule shader = GetResultOrFail(device.createShaderModule(ShaderModuleDescriptor{
      "solidFill", "@vertex fn vsMain() {}\n@fragment fn fsMain() {}", ShaderSourceKind::Wgsl}));
  const RenderPipeline pipeline =
      GetResultOrFail(device.createRenderPipeline(RenderPipelineDescriptor{
          "solid", layout,
          VertexState{
              shader,
              "vsMain",
              {VertexBufferLayout{
                  8, VertexStepMode::Vertex, {VertexAttribute{VertexFormat::Float32x2, 0, 0}}}}},
          FragmentState{shader, "fsMain", {ColorTargetState{TextureFormat::RGBA8Unorm}}}}));

  std::unique_ptr<CommandEncoder> encoder = GetResultOrFail(device.createCommandEncoder());
  RenderPassEncoder* pass = GetResultOrFail(encoder->beginRenderPass(RenderPassDescriptor{
      "pass", {RenderPassColorAttachment{view, LoadOp::Clear, StoreOp::Store, {}}}}));
  ASSERT_THAT(pass->setPipeline(pipeline), IsOk());
  ASSERT_THAT(pass->setVertexBuffer(0, vertices), IsOk());
  ASSERT_THAT(pass->setIndexBuffer(indices, IndexFormat::Uint16, 4), IsOk());
  ASSERT_THAT(pass->drawIndexed(6, 2, 1, -3, 1), IsOk());
  ASSERT_THAT(pass->setIndexBuffer(indices, IndexFormat::Uint32, 8), IsOk());
  ASSERT_THAT(pass->drawIndexed(3), IsOk());
  ASSERT_THAT(pass->end(), IsOk());
  auto commandBuffer = encoder->finish();
  ASSERT_THAT(commandBuffer, HasResult());
  ASSERT_THAT(device.submit(std::move(commandBuffer).result()), HasResult());

  // One line per command, slot identities only, every parameter spelled out including the
  // signed base vertex, so two draws differing in any field serialize differently.
  EXPECT_THAT(device.serialize(),
              HasSubstr("    setIndexBuffer buffer=buffer#1 format=Uint16 offsetBytes=4\n"
                        "    drawIndexed indexCount=6 instanceCount=2 firstIndex=1 baseVertex=-3 "
                        "firstInstance=1\n"
                        "    setIndexBuffer buffer=buffer#1 format=Uint32 offsetBytes=8\n"
                        "    drawIndexed indexCount=3 instanceCount=1 firstIndex=0 baseVertex=0 "
                        "firstInstance=0\n"
                        "    endRenderPass\n"));
}

TEST(RecordingDeviceTests, CopyTextureToTextureSerializesSourceDestinationAndSize) {
  RecordingDevice device;
  const Texture source = GetResultOrFail(device.createTexture(TextureDescriptor{
      "source", Extent2d{4, 4}, TextureFormat::RGBA8Unorm, TextureUsage::CopySrc}));
  const Texture destination = GetResultOrFail(device.createTexture(TextureDescriptor{
      "destination", Extent2d{4, 4}, TextureFormat::RGBA8Unorm, TextureUsage::CopyDst}));

  std::unique_ptr<CommandEncoder> encoder = GetResultOrFail(device.createCommandEncoder());
  ASSERT_THAT(encoder->copyTextureToTexture(source, destination, Extent2d{4, 4}), IsOk());
  auto commandBuffer = encoder->finish();
  ASSERT_THAT(commandBuffer, HasResult());
  ASSERT_THAT(device.submit(std::move(commandBuffer).result()), HasResult());

  // Line format: labeled src and dst identities each followed by their origin, then the copy
  // extent. The default origins are spelled out rather than omitted.
  EXPECT_THAT(device.serialize(),
              HasSubstr("  copyTextureToTexture src=texture#0 srcOrigin=(0, 0) dst=texture#1 "
                        "dstOrigin=(0, 0) copySize=4x4\n"));
}

TEST(RecordingDeviceTests, WriteTextureSerializesItsDestinationOrigin) {
  RecordingDevice device;
  const Texture destination = GetResultOrFail(device.createTexture(TextureDescriptor{
      "destination", Extent2d{8, 8}, TextureFormat::RGBA8Unorm, TextureUsage::CopyDst}));

  ASSERT_THAT(device.writeTexture(destination, MakeBytes(256 + 12),
                                  TexelCopyBufferLayout{0, 256, 2}, Extent2d{3, 2}, Origin2d{5, 1}),
              IsOk());
  ASSERT_THAT(device.writeTexture(destination, MakeBytes(256 + 12),
                                  TexelCopyBufferLayout{0, 256, 2}, Extent2d{3, 2}, Origin2d{0, 6}),
              IsOk());

  // Two uploads that differ only in where they land must serialize differently, or a recorded
  // stream cannot be used to tell them apart.
  EXPECT_THAT(device.serialize(),
              HasSubstr("writeTexture texture#0 offsetBytes=0 bytesPerRow=256 rowsPerImage=2 "
                        "writeSize=3x2 origin=(5, 1) byteCount=268"));
  EXPECT_THAT(device.serialize(),
              HasSubstr("writeTexture texture#0 offsetBytes=0 bytesPerRow=256 rowsPerImage=2 "
                        "writeSize=3x2 origin=(0, 6) byteCount=268"));
}

TEST(RecordingDeviceTests, CopyTextureToTextureSerializesSubRectangleOrigins) {
  RecordingDevice device;
  const Texture source = GetResultOrFail(device.createTexture(TextureDescriptor{
      "source", Extent2d{8, 8}, TextureFormat::RGBA8Unorm, TextureUsage::CopySrc}));
  const Texture destination = GetResultOrFail(device.createTexture(TextureDescriptor{
      "destination", Extent2d{8, 8}, TextureFormat::RGBA8Unorm, TextureUsage::CopyDst}));

  std::unique_ptr<CommandEncoder> encoder = GetResultOrFail(device.createCommandEncoder());
  ASSERT_THAT(encoder->copyTextureToTexture(source, destination, Extent2d{3, 2}, Origin2d{5, 1},
                                            Origin2d{0, 6}),
              IsOk());
  auto commandBuffer = encoder->finish();
  ASSERT_THAT(commandBuffer, HasResult());
  ASSERT_THAT(device.submit(std::move(commandBuffer).result()), HasResult());

  // Two copies that differ only in where they read and write must serialize differently, or a
  // recorded stream cannot be used to tell them apart.
  EXPECT_THAT(device.serialize(),
              HasSubstr("  copyTextureToTexture src=texture#0 srcOrigin=(5, 1) dst=texture#1 "
                        "dstOrigin=(0, 6) copySize=3x2\n"));
}

TEST(RecordingDeviceTests, SpirvShaderModuleSerializesWordCountAndHash) {
  RecordingDevice device;
  const ShaderModule module = GetResultOrFail(device.createShaderModule(ShaderModuleDescriptor{
      "spirvFill", "", ShaderSourceKind::Spirv, {0x07230203u, 0x00010300u, 0x0008000bu}}));
  (void)module;

  // Binary modules record word count + content hash; the text-kind sourceBytes/sourceHash pair
  // must not appear (the golden test above pins the text-kind format byte-for-byte).
  EXPECT_THAT(device.serialize(),
              HasSubstr("createShaderModule shaderModule#0 label=\"spirvFill\" sourceKind=Spirv "
                        "spirvWords=3 spirvHash="));
  EXPECT_THAT(device.serialize(), Not(HasSubstr("sourceBytes")));
}

TEST(RecordingDeviceTests, SpirvShaderModuleSerializationIsDeterministic) {
  const auto record = [](RecordingDevice& device) {
    const ShaderModule module = GetResultOrFail(device.createShaderModule(ShaderModuleDescriptor{
        "spirvFill", "", ShaderSourceKind::Spirv, {0x07230203u, 0x00010300u}}));
    (void)module;
  };
  RecordingDevice first;
  RecordingDevice second;
  record(first);
  record(second);
  EXPECT_THAT(first.serialize(), Eq(second.serialize()));
}

TEST(RecordingDeviceTests, DestinationOverBlendStateRoundTrips) {
  RecordingDevice device;
  const BindGroupLayout bindGroupLayout =
      GetResultOrFail(device.createBindGroupLayout(BindGroupLayoutDescriptor{
          "underlayBindings",
          {BindGroupLayoutEntry{0, ShaderStage::Vertex | ShaderStage::Fragment,
                                BindingType::UniformBuffer}}}));
  const PipelineLayout pipelineLayout = GetResultOrFail(
      device.createPipelineLayout(PipelineLayoutDescriptor{"underlayLayout", {bindGroupLayout}}));
  const ShaderModule shader = GetResultOrFail(device.createShaderModule(ShaderModuleDescriptor{
      "underlay", "@vertex fn vsMain() {}\n@fragment fn fsMain() {}", ShaderSourceKind::Wgsl}));

  // `result = dst + src * (1 - dst.alpha)`: the destination-over term a background pass needs to
  // land underneath premultiplied content already in the attachment.
  const BlendComponent destinationOver{BlendFactor::OneMinusDstAlpha, BlendFactor::One,
                                       BlendOperation::Add};
  const RenderPipeline pipeline =
      GetResultOrFail(device.createRenderPipeline(RenderPipelineDescriptor{
          "underlay", pipelineLayout, VertexState{shader, "vsMain", {}},
          FragmentState{shader,
                        "fsMain",
                        {ColorTargetState{TextureFormat::RGBA8Unorm,
                                          BlendState{destinationOver, destinationOver}}}},
          PrimitiveTopology::TriangleList, CullMode::None}));
  EXPECT_TRUE(pipeline.isValid());

  EXPECT_THAT(device.serialize(),
              HasSubstr("blend={color={srcFactor=OneMinusDstAlpha dstFactor=One operation=Add} "
                        "alpha={srcFactor=OneMinusDstAlpha dstFactor=One operation=Add}}"));
}

TEST(RecordingDeviceTests, SerializationContainsNoPointers) {
  RecordingDevice device;
  RecordRepresentativeStream(device);

  EXPECT_THAT(device.serialize(), Not(HasSubstr("0x")));
}

TEST(RecordingDeviceTests, DeviceUsedFromAnotherThreadInTurnIsAllowed) {
  RecordingDevice device;
  const Buffer first =
      GetResultOrFail(device.createBuffer(BufferDescriptor{"first", 16, BufferUsage::CopyDst}));
  EXPECT_THAT(first.isValid(), testing::IsTrue());

  std::thread([&device] {
    const Buffer second =
        GetResultOrFail(device.createBuffer(BufferDescriptor{"second", 16, BufferUsage::CopyDst}));
    EXPECT_THAT(second.isValid(), testing::IsTrue());
    device.poll();
  }).join();

  device.poll();
}

class NoOpDeviceObserver : public DeviceObserver {
public:
  void onBufferCreated() override {}
  void onTextureCreated() override {}
  void onTextureReleased() override {}
  void onBindGroupCreated() override {}
  void onBufferWritten(uint64_t /*byteCount*/) override {}
  void onTextureWritten(uint64_t /*byteCount*/) override {}
  void onSubmitted(uint64_t /*commandBufferCount*/, uint64_t /*drawCount*/) override {}
};

TEST(RecordingDeviceTests, SameThreadReentryInsideExclusiveUseIsAllowed) {
  class ReentrantObserver : public NoOpDeviceObserver {
  public:
    ReentrantObserver(Device& device, Buffer handleToDrop)
        : device_(device), handleToDrop_(std::move(handleToDrop)) {}
    void onBufferCreated() override {
      ++calls;
      device_.poll();
      handleToDrop_ = Buffer{};
    }
    int calls = 0;

  private:
    Device& device_;
    Buffer handleToDrop_;
  };

  RecordingDevice device;
  Buffer dropInsideCallback =
      GetResultOrFail(device.createBuffer(BufferDescriptor{"drop", 16, BufferUsage::CopyDst}));
  ReentrantObserver observer(device, std::move(dropInsideCallback));
  ASSERT_THAT(device.installObserver(observer), IsOk());
  const Buffer buffer =
      GetResultOrFail(device.createBuffer(BufferDescriptor{"reentrant", 16, BufferUsage::CopyDst}));
  EXPECT_THAT(buffer.isValid(), testing::IsTrue());
  EXPECT_EQ(observer.calls, 1);
  device.removeObserver(observer);

  // An orderly handoff to another thread after reentry proves nesting depth returned to zero.
  std::thread([&device] { device.poll(); }).join();
}

TEST(RecordingDeviceTests, SecondThreadInsideTheDeviceAbortsAtItsEntryPoint) {
  if (!Device::ChecksExclusiveUseForTest()) {
    GTEST_SKIP() << "the exclusive-use check is compiled into debug and sanitizer builds only";
  }
  GTEST_FLAG_SET(death_test_style, "threadsafe");

  class SecondThreadObserver : public NoOpDeviceObserver {
  public:
    explicit SecondThreadObserver(Device& device) : device_(device) {}
    void onBufferCreated() override {
      std::thread([this] { device_.poll(); }).join();
    }

  private:
    Device& device_;
  };

  EXPECT_DEATH(
      {
        RecordingDevice device;
        SecondThreadObserver observer(device);
        ASSERT_THAT(device.installObserver(observer), IsOk());
        (void)device.createBuffer(BufferDescriptor{"trigger", 16, BufferUsage::CopyDst});
      },
      "Device::poll entered from a second thread");
}

TEST(RecordingDeviceTests, SecondThreadRaiiHandleReleaseAbortsAtItsEntryPoint) {
  if (!Device::ChecksExclusiveUseForTest()) {
    GTEST_SKIP() << "the exclusive-use check is compiled into debug and sanitizer builds only";
  }
  GTEST_FLAG_SET(death_test_style, "threadsafe");

  class SecondThreadDropObserver : public NoOpDeviceObserver {
  public:
    explicit SecondThreadDropObserver(Buffer handle) : handle_(std::move(handle)) {}
    void onBufferCreated() override {
      std::thread([this] { handle_ = Buffer{}; }).join();
    }

  private:
    Buffer handle_;
  };

  EXPECT_DEATH(
      {
        RecordingDevice device;
        Buffer handle = GetResultOrFail(
            device.createBuffer(BufferDescriptor{"victim", 16, BufferUsage::CopyDst}));
        SecondThreadDropObserver observer(std::move(handle));
        ASSERT_THAT(device.installObserver(observer), IsOk());
        (void)device.createBuffer(BufferDescriptor{"trigger", 16, BufferUsage::CopyDst});
      },
      "Device::releaseFromRaii entered from a second thread");
}

TEST(RecordingDeviceTests, SecondThreadCommandEncoderRecordingAbortsAtItsEntryPoint) {
  if (!Device::ChecksExclusiveUseForTest()) {
    GTEST_SKIP() << "the exclusive-use check is compiled into debug and sanitizer builds only";
  }
  GTEST_FLAG_SET(death_test_style, "threadsafe");

  class SecondThreadEncoderObserver : public NoOpDeviceObserver {
  public:
    explicit SecondThreadEncoderObserver(CommandEncoder& encoder) : encoder_(encoder) {}
    void onBufferCreated() override {
      std::thread([this] { (void)encoder_.recordedCommandCount(); }).join();
    }

  private:
    CommandEncoder& encoder_;
  };

  EXPECT_DEATH(
      {
        RecordingDevice device;
        std::unique_ptr<CommandEncoder> encoder = GetResultOrFail(device.createCommandEncoder());
        SecondThreadEncoderObserver observer(*encoder);
        ASSERT_THAT(device.installObserver(observer), IsOk());
        (void)device.createBuffer(BufferDescriptor{"trigger", 16, BufferUsage::CopyDst});
      },
      "CommandEncoder::recordedCommandCount entered from a second thread");
}

}  // namespace
}  // namespace donner::gpu
