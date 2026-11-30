/// @file
/// A host texture lent to a `<foreignObject>` with geode::WrapHostTexture is sampled directly by
/// a Geode renderer on its device, never read back or uploaded, and handed back to the host
/// exactly once when nothing samples it any more.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/editor/tests/ExpectedBitmap.h"
#include "donner/gpu/Device.h"
#include "donner/gpu/TextureExport.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/components/resources/RenderTargetComponent.h"
#include "donner/svg/renderer/GeodeHostTexture.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/tests/HostTextureTestUtils.h"

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::ComposeExpectedFrame;
using editor::tests::PixelmatchIdentityParams;
using geode::GeodeDevice;
using geode::HostTextureFrame;
using geode::WrapHostTexture;
using test::MakeHostTexture;
using test::Texel;
using testing::Eq;
using testing::IsFalse;
using testing::IsTrue;

/// The device every test that does not tear its device down shares.
std::shared_ptr<GeodeDevice> SharedDevice() {
  static std::shared_ptr<GeodeDevice> device(GeodeDevice::CreateHeadless());
  return device;
}

/// A fresh device, for tests that lose or destroy it.
std::shared_ptr<GeodeDevice> FreshDevice() {
  return std::shared_ptr<GeodeDevice>(GeodeDevice::CreateHeadless());
}

constexpr std::string_view kBackdrop = "<rect width='16' height='16' fill='#3070c0'/>";
constexpr std::string_view kElement = "<foreignObject id='fo' x='3' y='5' width='4' height='3'/>";
const Vector2i kFrameSize(4, 3);
const Vector2i kFrameOffset(3, 5);

/// Parses a 16x16 document drawing \p body over the backdrop.
std::optional<SVGDocument> Parse(std::string_view body) {
  const std::string source = "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>" +
                             std::string(kBackdrop) + std::string(body) + "</svg>";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Parse error: " << parsed.error();
    return std::nullopt;
  }
  return std::move(parsed.result());
}

/// The `#fo` element of \p document.
SVGForeignObjectElement ForeignObject(SVGDocument& document) {
  return document.querySelector("#fo")->cast<SVGForeignObjectElement>();
}

/// An opaque texel that differs at every position of a frame up to 5x5.
Texel PatternTexel(int x, int y) {
  return {static_cast<std::uint8_t>(20 + 45 * x), static_cast<std::uint8_t>(30 + 40 * y), 200, 255};
}

/// An opaque texel of one color.
auto Solid(Texel color) {
  return [color](int, int) { return color; };
}

/// The frame of a texture of \p size on \p device with \p texel at each position.
template <typename TexelFunction>
HostTextureFrame WrapPattern(GeodeDevice& device, Vector2i size, TexelFunction texel,
                             std::function<void()> onRetired = {}) {
  return WrapHostTexture(device, MakeHostTexture(device, size, texel), size, std::move(onRetired));
}

/// The rendered frame of \p document through \p renderer.
RendererBitmap Draw(RendererGeode& renderer, SVGDocument& document) {
  renderer.draw(document);
  return renderer.takeSnapshot();
}

/// A tightly packed bitmap of \p size whose pixel at (x, y) is \p texel(x, y): the pixels a host
/// texture written with the same function holds.
template <typename TexelFunction>
RendererBitmap TexelBitmap(Vector2i size, TexelFunction texel) {
  RendererBitmap bitmap;
  bitmap.dimensions = size;
  bitmap.rowBytes = static_cast<std::size_t>(size.x) * 4u;
  for (int y = 0; y < size.y; ++y) {
    for (int x = 0; x < size.x; ++x) {
      const Texel value = texel(x, y);
      bitmap.pixels.insert(bitmap.pixels.end(), value.begin(), value.end());
    }
  }
  return bitmap;
}

/// The backdrop alone, rendered on the shared device.
RendererBitmap Backdrop() {
  std::optional<SVGDocument> document = Parse("");
  RendererGeode renderer(SharedDevice());
  return Draw(renderer, *document);
}

/// The render target counters of \p document.
const components::RenderTargetCounters& Counters(SVGDocument& document) {
  return document.registry().ctx().get<components::RenderTargetCounters>();
}

/// Retires what can retire on \p device, waiting for its queue first.
void Settle(GeodeDevice& device) {
  (void)device.waitForQueueIdle();
  device.processHostTextureRetirements();
}

TEST(ForeignObjectHostTextureTests, DrawsHostTextureInRectangle) {
  std::optional<SVGDocument> document = Parse(kElement);
  ASSERT_THAT(document.has_value(), IsTrue());
  HostTextureFrame frame = WrapPattern(*SharedDevice(), kFrameSize, PatternTexel);
  ASSERT_THAT(ForeignObject(*document).setRenderTarget(frame.frame), IsTrue());

  RendererGeode renderer(SharedDevice());
  CompareBitmapToBitmap(Draw(renderer, *document),
                        ComposeExpectedFrame(Backdrop(), TexelBitmap(kFrameSize, PatternTexel), kFrameOffset),
                        "foreign_object_host_texture_1to1", PixelmatchIdentityParams());
}

TEST(ForeignObjectHostTextureTests, DrawsUnderTransformClipAndOpacity) {
  const Texel color{200, 40, 40, 255};
  for (const auto& [name, element, expected] :
       {std::tuple<std::string_view, std::string_view, std::string_view>{
            "transform",
            "<g transform='translate(2 1)'><foreignObject id='fo' x='3' y='5' width='4' "
            "height='3' transform='translate(5 2)'/></g>",
            "<rect x='10' y='8' width='4' height='3' fill='rgb(200,40,40)'/>"},
        {"clip path",
         "<clipPath id='c' clipPathUnits='userSpaceOnUse'><rect width='5' height='16'/>"
         "</clipPath><foreignObject id='fo' x='3' y='5' width='4' height='3' "
         "clip-path='url(#c)'/>",
         "<rect x='3' y='5' width='2' height='3' fill='rgb(200,40,40)'/>"},
        {"group opacity",
         "<g opacity='0.5'><foreignObject id='fo' x='3' y='5' width='4' height='3'/></g>",
         "<g opacity='0.5'><rect x='3' y='5' width='4' height='3' fill='rgb(200,40,40)'/></g>"}}) {
    SCOPED_TRACE(name);
    std::optional<SVGDocument> document = Parse(element);
    std::optional<SVGDocument> reference = Parse(expected);
    ASSERT_THAT(document.has_value() && reference.has_value(), IsTrue());
    HostTextureFrame frame = WrapPattern(*SharedDevice(), kFrameSize, Solid(color));
    ASSERT_THAT(ForeignObject(*document).setRenderTarget(frame.frame), IsTrue());
    RendererGeode renderer(SharedDevice());
    RendererGeode referenceRenderer(SharedDevice());
    CompareBitmapToBitmap(Draw(renderer, *document), Draw(referenceRenderer, *reference),
                          "foreign_object_host_texture_effects", PixelmatchIdentityParams());
  }
}

TEST(ForeignObjectHostTextureTests, NoReadbackAndNoUpload) {
  std::optional<SVGDocument> document = Parse(kElement);
  ASSERT_THAT(document.has_value(), IsTrue());
  RendererGeode renderer(SharedDevice());
  // Warm the frame up without a binding, so only the binding differs below.
  renderer.draw(*document);
  renderer.draw(*document);
  (void)renderer.consumeReadbackStats();

  HostTextureFrame frame = WrapPattern(*SharedDevice(), kFrameSize, PatternTexel);
  ASSERT_THAT(ForeignObject(*document).setRenderTarget(frame.frame), IsTrue());
  renderer.draw(*document);
  EXPECT_THAT(renderer.lastFrameTimings().counters.textureWriteBytes, Eq(0u))
      << "a host texture is sampled where it is, never uploaded";
  EXPECT_THAT(renderer.consumeReadbackStats().count, Eq(0)) << "and never read back";
  EXPECT_THAT(Counters(*document).skippedTextureDraws, Eq(0u));
  // The capture below is the test's own explicit readback.
  CompareBitmapToBitmap(renderer.takeSnapshot(),
                        ComposeExpectedFrame(Backdrop(), TexelBitmap(kFrameSize, PatternTexel), kFrameOffset),
                        "foreign_object_host_texture_no_upload", PixelmatchIdentityParams());
}

TEST(ForeignObjectHostTextureTests, InvalidTexturesPaintNothingAndAreCounted) {
  std::shared_ptr<GeodeDevice> otherDevice = FreshDevice();
  struct Case {
    std::string_view name;
    HostTextureFrame frame;
  };
  Case cases[] = {
      {"another device's texture",
       WrapHostTexture(*SharedDevice(), MakeHostTexture(*otherDevice, kFrameSize, PatternTexel),
                       kFrameSize)},
      {"BGRA format", WrapHostTexture(*SharedDevice(),
                                      MakeHostTexture(*SharedDevice(), kFrameSize, PatternTexel,
                                                      {.format = gpu::TextureFormat::BGRA8Unorm}),
                                      kFrameSize)},
      {"no sampled usage",
       WrapHostTexture(
           *SharedDevice(),
           MakeHostTexture(*SharedDevice(), kFrameSize, PatternTexel,
                           {.usage = gpu::TextureUsage::CopyDst | gpu::TextureUsage::CopySrc}),
           kFrameSize)},
      {"content larger than the texture",
       WrapHostTexture(*SharedDevice(), MakeHostTexture(*SharedDevice(), kFrameSize, PatternTexel),
                       kFrameSize + Vector2i(1, 0))},
  };
  const RendererBitmap backdrop = Backdrop();
  std::uint64_t skipped = 0;
  for (Case& invalid : cases) {
    SCOPED_TRACE(invalid.name);
    std::optional<SVGDocument> document = Parse(kElement);
    ASSERT_THAT(document.has_value(), IsTrue());
    ASSERT_THAT(ForeignObject(*document).setRenderTarget(invalid.frame.frame), IsTrue());
    RendererGeode renderer(SharedDevice());
    CompareBitmapToBitmap(Draw(renderer, *document), backdrop,
                          "foreign_object_host_texture_invalid", PixelmatchIdentityParams());
    EXPECT_THAT(Counters(*document).skippedTextureDraws, Eq(1u));
    ++skipped;
  }
  EXPECT_THAT(skipped, Eq(std::size(cases)));
}

TEST(ForeignObjectHostTextureTests, RendererOnAnotherDevicePaintsNothing) {
  std::shared_ptr<GeodeDevice> otherDevice = FreshDevice();
  std::optional<SVGDocument> document = Parse(kElement);
  ASSERT_THAT(document.has_value(), IsTrue());
  HostTextureFrame frame = WrapPattern(*SharedDevice(), kFrameSize, PatternTexel);
  ASSERT_THAT(ForeignObject(*document).setRenderTarget(frame.frame), IsTrue());
  RendererGeode renderer(otherDevice);
  renderer.draw(*document);
  EXPECT_THAT(Counters(*document).skippedTextureDraws, Eq(1u));
  EXPECT_THAT(renderer.consumeReadbackStats().count, Eq(0));
}

/// Counts the callbacks of one lease and checks they run without document access.
struct RetirementProbe {
  std::atomic<int> calls = 0;
  std::atomic<bool> calledUnderAccess = false;
  const SVGDocument* document = nullptr;

  std::function<void()> callback() {
    return [this] {
      calls.fetch_add(1);
      if (document != nullptr && document->handle()->currentThreadHasAccess()) {
        calledUnderAccess.store(true);
      }
    };
  }
};

TEST(ForeignObjectHostTextureTests, NeverBoundFrameRetiresWhenDropped) {
  RetirementProbe probe;
  std::shared_ptr<geode::HostTextureLease> lease;
  {
    HostTextureFrame frame =
        WrapPattern(*SharedDevice(), kFrameSize, PatternTexel, probe.callback());
    lease = frame.lease;
    SharedDevice()->processHostTextureRetirements();
    EXPECT_THAT(lease->retired(), IsFalse()) << "the frame is still held";
  }
  Settle(*SharedDevice());
  EXPECT_THAT(lease->retired(), IsTrue());
  EXPECT_THAT(probe.calls.load(), Eq(1));
  EXPECT_THAT(lease->reclaimTexture().isValid(), IsTrue()) << "the texture comes back";
  EXPECT_THAT(lease->reclaimTexture().isValid(), IsFalse()) << "once";
  Settle(*SharedDevice());
  EXPECT_THAT(probe.calls.load(), Eq(1));
}

TEST(ForeignObjectHostTextureTests, ReplacedFramesRetireAfterTheirDraws) {
  std::optional<SVGDocument> document = Parse(kElement);
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = ForeignObject(*document);
  RetirementProbe neverDrawn;
  RetirementProbe drawn;
  neverDrawn.document = &*document;
  drawn.document = &*document;
  std::shared_ptr<geode::HostTextureLease> neverDrawnLease;
  std::shared_ptr<geode::HostTextureLease> drawnLease;
  {
    HostTextureFrame first =
        WrapPattern(*SharedDevice(), kFrameSize, PatternTexel, neverDrawn.callback());
    HostTextureFrame second =
        WrapPattern(*SharedDevice(), kFrameSize, PatternTexel, drawn.callback());
    neverDrawnLease = first.lease;
    drawnLease = second.lease;
    ASSERT_THAT(element.setRenderTarget(first.frame), IsTrue());
    ASSERT_THAT(element.setRenderTarget(second.frame), IsTrue());
  }

  RendererGeode renderer(SharedDevice());
  renderer.draw(*document);
  ASSERT_THAT(element.setRenderTarget(
                  WrapPattern(*SharedDevice(), kFrameSize, Solid({1, 2, 3, 255})).frame),
              IsTrue());
  EXPECT_THAT(drawnLease->retired(), IsFalse())
      << "a frame that was drawn waits until something retires it on the device's thread";
  renderer.draw(*document);
  Settle(*SharedDevice());

  EXPECT_THAT(neverDrawnLease->retired(), IsTrue()) << "replaced before any draw";
  EXPECT_THAT(drawnLease->retired(), IsTrue()) << "replaced after a draw";
  EXPECT_THAT(neverDrawn.calls.load(), Eq(1));
  EXPECT_THAT(drawn.calls.load(), Eq(1));
  EXPECT_THAT(neverDrawn.calledUnderAccess.load() || drawn.calledUnderAccess.load(), IsFalse())
      << "callbacks never run under document access";
}

TEST(ForeignObjectHostTextureTests, RemovedElementRetiresItsFrame) {
  std::optional<SVGDocument> document = Parse(kElement);
  ASSERT_THAT(document.has_value(), IsTrue());
  RetirementProbe probe;
  std::shared_ptr<geode::HostTextureLease> lease;
  RendererGeode renderer(SharedDevice());
  {
    SVGForeignObjectElement element = ForeignObject(*document);
    HostTextureFrame frame =
        WrapPattern(*SharedDevice(), kFrameSize, PatternTexel, probe.callback());
    lease = frame.lease;
    ASSERT_THAT(element.setRenderTarget(frame.frame), IsTrue());
    renderer.draw(*document);
    element.remove();
  }
  renderer.draw(*document);
  Settle(*SharedDevice());
  EXPECT_THAT(lease->retired(), IsTrue());
  EXPECT_THAT(probe.calls.load(), Eq(1));
}

TEST(ForeignObjectHostTextureTests, DestroyedDocumentRetiresItsFrames) {
  RetirementProbe probe;
  std::shared_ptr<geode::HostTextureLease> lease;
  RendererGeode renderer(SharedDevice());
  {
    std::optional<SVGDocument> document = Parse(kElement);
    ASSERT_THAT(document.has_value(), IsTrue());
    HostTextureFrame frame =
        WrapPattern(*SharedDevice(), kFrameSize, PatternTexel, probe.callback());
    lease = frame.lease;
    ASSERT_THAT(ForeignObject(*document).setRenderTarget(frame.frame), IsTrue());
    renderer.draw(*document);
  }
  Settle(*SharedDevice());
  EXPECT_THAT(lease->retired(), IsTrue());
  EXPECT_THAT(probe.calls.load(), Eq(1));
}

TEST(ForeignObjectHostTextureTests, RendererTeardownLeavesRetirementToTheDevice) {
  RetirementProbe probe;
  std::shared_ptr<geode::HostTextureLease> lease;
  {
    RendererGeode renderer(SharedDevice());
    std::optional<SVGDocument> document = Parse(kElement);
    ASSERT_THAT(document.has_value(), IsTrue());
    HostTextureFrame frame =
        WrapPattern(*SharedDevice(), kFrameSize, PatternTexel, probe.callback());
    lease = frame.lease;
    ASSERT_THAT(ForeignObject(*document).setRenderTarget(frame.frame), IsTrue());
    renderer.draw(*document);
    frame = HostTextureFrame{};
    document.reset();
  }
  EXPECT_THAT(probe.calls.load(), Eq(0))
      << "a renderer's teardown runs no callbacks; the device is still in use";
  Settle(*SharedDevice());
  EXPECT_THAT(lease->retired(), IsTrue());
  EXPECT_THAT(probe.calls.load(), Eq(1));
}

TEST(ForeignObjectHostTextureTests, RendererHoldingTheLastDeviceReferenceRetiresAtTeardown) {
  RetirementProbe probe;
  std::shared_ptr<geode::HostTextureLease> lease;
  std::shared_ptr<GeodeDevice> device = FreshDevice();
  std::weak_ptr<GeodeDevice> weakDevice = device;
  auto renderer = std::make_unique<RendererGeode>(device);
  {
    std::optional<SVGDocument> document = Parse(kElement);
    ASSERT_THAT(document.has_value(), IsTrue());
    HostTextureFrame frame = WrapPattern(*device, kFrameSize, PatternTexel, probe.callback());
    lease = frame.lease;
    ASSERT_THAT(ForeignObject(*document).setRenderTarget(frame.frame), IsTrue());
    renderer->draw(*document);
  }
  device.reset();
  EXPECT_THAT(probe.calls.load(), Eq(0));
  renderer.reset();
  EXPECT_THAT(weakDevice.expired(), IsTrue());
  EXPECT_THAT(lease->retired(), IsTrue()) << "the device's teardown retires it";
  EXPECT_THAT(probe.calls.load(), Eq(1));
}

TEST(ForeignObjectHostTextureTests, DeviceTeardownRetiresBoundFrames) {
  RetirementProbe probe;
  std::shared_ptr<geode::HostTextureLease> lease;
  std::optional<SVGDocument> document = Parse(kElement);
  ASSERT_THAT(document.has_value(), IsTrue());
  {
    std::shared_ptr<GeodeDevice> device = FreshDevice();
    HostTextureFrame frame = WrapPattern(*device, kFrameSize, PatternTexel, probe.callback());
    lease = frame.lease;
    ASSERT_THAT(ForeignObject(*document).setRenderTarget(frame.frame), IsTrue());
    RendererGeode renderer(device);
    renderer.draw(*document);
  }
  EXPECT_THAT(lease->retired(), IsTrue()) << "the device's teardown retires a frame still bound";
  EXPECT_THAT(probe.calls.load(), Eq(1));
  EXPECT_THAT(ForeignObject(*document).hasRenderTarget(), IsTrue());
  document.reset();
  EXPECT_THAT(probe.calls.load(), Eq(1)) << "and the later release does not retire it again";
}

TEST(ForeignObjectHostTextureTests, DeviceLossRetiresFramesAndPaintsNothing) {
  std::shared_ptr<GeodeDevice> device = FreshDevice();
  RetirementProbe probe;
  std::optional<SVGDocument> document = Parse(kElement);
  ASSERT_THAT(document.has_value(), IsTrue());
  probe.document = &*document;
  HostTextureFrame frame = WrapPattern(*device, kFrameSize, PatternTexel, probe.callback());
  ASSERT_THAT(ForeignObject(*document).setRenderTarget(frame.frame), IsTrue());
  RendererGeode renderer(device);
  renderer.draw(*document);
  EXPECT_THAT(frame.lease->retired(), IsFalse());

  device->markDeviceLost("test: host texture frames retire on device loss");
  renderer.draw(*document);
  EXPECT_THAT(frame.lease->retired(), IsTrue());
  EXPECT_THAT(probe.calls.load(), Eq(1));
  EXPECT_THAT(probe.calledUnderAccess.load(), IsFalse());
  EXPECT_THAT(ForeignObject(*document).hasRenderTarget(), IsTrue()) << "the binding stays";
}

TEST(ForeignObjectHostTextureTests, ReclaimedTextureCanBeLentAgain) {
  std::optional<SVGDocument> document = Parse(kElement);
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = ForeignObject(*document);
  HostTextureFrame first = WrapPattern(*SharedDevice(), kFrameSize, PatternTexel);
  std::shared_ptr<geode::HostTextureLease> lease = first.lease;
  ASSERT_THAT(element.setRenderTarget(std::move(first.frame)), IsTrue());
  RendererGeode renderer(SharedDevice());
  renderer.draw(*document);
  element.clearRenderTarget();
  Settle(*SharedDevice());
  ASSERT_THAT(lease->retired(), IsTrue());

  // The host writes the reclaimed texture again and binds it as the next frame.
  gpu::Texture texture = lease->reclaimTexture();
  ASSERT_THAT(texture.isValid(), IsTrue());
  const Texel color{40, 200, 40, 255};
  const std::uint32_t bytesPerRow = 256;
  std::vector<std::uint8_t> data(bytesPerRow * kFrameSize.y, 0);
  for (int y = 0; y < kFrameSize.y; ++y) {
    for (int x = 0; x < kFrameSize.x; ++x) {
      std::copy(color.begin(), color.end(), data.begin() + y * bytesPerRow + x * 4);
    }
  }
  ASSERT_THAT(
      SharedDevice()
          ->runtimeDevice()
          .writeTexture(texture, data,
                        gpu::TexelCopyBufferLayout{.bytesPerRow = bytesPerRow, .rowsPerImage = 3},
                        gpu::Extent2d{4, 3})
          .hasError(),
      IsFalse());
  ASSERT_THAT(element.setRenderTarget(
                  WrapHostTexture(*SharedDevice(), std::move(texture), kFrameSize).frame),
              IsTrue());
  CompareBitmapToBitmap(Draw(renderer, *document),
                        ComposeExpectedFrame(Backdrop(), TexelBitmap(kFrameSize, Solid(color)), kFrameOffset),
                        "foreign_object_host_texture_reclaimed", PixelmatchIdentityParams());
}

TEST(ForeignObjectHostTextureTests, CallbackMayDropTheRendererAndTheDevice) {
  std::optional<SVGDocument> document = Parse(kElement);
  ASSERT_THAT(document.has_value(), IsTrue());
  std::shared_ptr<GeodeDevice> device = FreshDevice();
  GeodeDevice* const deviceForWaits = device.get();
  std::weak_ptr<GeodeDevice> weakDevice = device;
  auto renderer = std::make_unique<RendererGeode>(device);
  int calls = 0;
  HostTextureFrame frame = WrapPattern(*device, kFrameSize, PatternTexel, [&] {
    ++calls;
    // The renderer holds the last reference to the device, so this tears both down.
    renderer.reset();
  });
  const std::shared_ptr<geode::HostTextureLease> lease = frame.lease;
  device.reset();
  ASSERT_THAT(ForeignObject(*document).setRenderTarget(frame.frame), IsTrue());
  frame = HostTextureFrame{};
  renderer->draw(*document);
  ForeignObject(*document).clearRenderTarget();

  // The lease retires inside a later draw, whose own retirement pass runs the callback.
  for (int attempt = 0; attempt < 4 && renderer != nullptr; ++attempt) {
    renderer->draw(*document);
    if (renderer != nullptr) {
      (void)deviceForWaits->waitForQueueIdle();
    }
  }
  EXPECT_THAT(renderer, testing::IsNull()) << "the callback ran inside a draw";
  EXPECT_THAT(weakDevice.expired(), IsTrue());
  EXPECT_THAT(lease->retired(), IsTrue());
  EXPECT_THAT(calls, Eq(1));
}

TEST(ForeignObjectHostTextureTests, CallbackMayBindTheNextFrame) {
  std::optional<SVGDocument> document = Parse(kElement);
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = ForeignObject(*document);
  const Texel color{40, 200, 40, 255};
  RetirementProbe next;
  next.document = &*document;
  std::shared_ptr<geode::HostTextureLease> nextLease;
  bool calledUnderAccess = false;
  bool rebound = false;
  HostTextureFrame first = WrapPattern(*SharedDevice(), kFrameSize, PatternTexel, [&] {
    calledUnderAccess = document->handle()->currentThreadHasAccess();
    HostTextureFrame frame =
        WrapPattern(*SharedDevice(), kFrameSize, Solid(color), next.callback());
    nextLease = frame.lease;
    rebound = element.setRenderTarget(std::move(frame.frame));
  });
  const std::shared_ptr<geode::HostTextureLease> firstLease = first.lease;
  ASSERT_THAT(element.setRenderTarget(std::move(first.frame)), IsTrue());
  first = HostTextureFrame{};
  RendererGeode renderer(SharedDevice());
  renderer.draw(*document);
  element.clearRenderTarget();

  // The first lease retires inside a later draw, and its callback binds the next frame there.
  for (int attempt = 0; attempt < 4 && nextLease == nullptr; ++attempt) {
    renderer.draw(*document);
    (void)SharedDevice()->waitForQueueIdle();
  }
  ASSERT_THAT(nextLease, testing::NotNull());
  EXPECT_THAT(firstLease->retired(), IsTrue());
  EXPECT_THAT(rebound, IsTrue());
  EXPECT_THAT(calledUnderAccess, IsFalse()) << "Donner holds no document access in a callback";
  CompareBitmapToBitmap(Draw(renderer, *document),
                        ComposeExpectedFrame(Backdrop(), TexelBitmap(kFrameSize, Solid(color)), kFrameOffset),
                        "foreign_object_host_texture_rebound", PixelmatchIdentityParams());

  element.clearRenderTarget();
  Settle(*SharedDevice());
  EXPECT_THAT(nextLease->retired(), IsTrue());
  EXPECT_THAT(next.calls.load(), Eq(1));
  EXPECT_THAT(next.calledUnderAccess.load(), IsFalse());
}

TEST(ForeignObjectHostTextureTests, RegistrationOfAnotherContextsTexturePaintsNothing) {
  // A texture this device only registered, from another context's export, is not this device's to
  // sample on the host's terms: a registration may hold submission back until its producer is done.
  std::unique_ptr<GeodeDevice> producer = GeodeDevice::CreateOverPhysicalDeviceOwner(
      SharedDevice()->physicalDeviceOwner(), gpu::TextureFormat::RGBA8Unorm);
  ASSERT_THAT(producer, testing::NotNull());
  gpu::Texture produced = MakeHostTexture(*producer, kFrameSize, PatternTexel);
  gpu::Result<gpu::TextureExport> exported = producer->runtimeDevice().exportTexture(produced);
  if (exported.hasError()) {
    GTEST_SKIP() << "this backend cannot export textures between contexts";
  }
  gpu::Result<gpu::Texture> registered =
      SharedDevice()->runtimeDevice().registerTexture(exported.result());
  if (registered.hasError()) {
    GTEST_SKIP() << "this backend cannot register another context's texture";
  }
  ASSERT_THAT(registered.result().deviceId(), Eq(SharedDevice()->runtimeDevice().deviceId()));

  std::optional<SVGDocument> document = Parse(kElement);
  ASSERT_THAT(document.has_value(), IsTrue());
  HostTextureFrame frame =
      WrapHostTexture(*SharedDevice(), std::move(registered).result(), kFrameSize);
  ASSERT_THAT(ForeignObject(*document).setRenderTarget(frame.frame), IsTrue());
  RendererGeode renderer(SharedDevice());
  CompareBitmapToBitmap(Draw(renderer, *document), Backdrop(),
                        "foreign_object_host_texture_registered", PixelmatchIdentityParams());
  EXPECT_THAT(Counters(*document).skippedTextureDraws, Eq(1u));
  EXPECT_THAT(SharedDevice()->isDeviceLost(), IsFalse());
  ForeignObject(*document).clearRenderTarget();
  frame = HostTextureFrame{};
  Settle(*SharedDevice());
  (void)producer->waitForQueueIdle();
}

}  // namespace
}  // namespace donner::svg
