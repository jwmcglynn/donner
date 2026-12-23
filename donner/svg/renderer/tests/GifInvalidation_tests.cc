/// @file
/// Tests that animated GIF `<image>` playback advances frames on `setTime`, reports scheduling
/// boundaries via `AnimationSystem::nextAnimationFrameTime()`, updates rendered output without
/// reparsing, restyling, re-laying out, or rebuilding the render tree, enforces `SecureStatic` and
/// sub-document frame-0 boundaries, and uploads exactly one resident GPU texture per frame change
/// with zero readbacks on Geode.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/encoding/Base64.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVG.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/style/StyleCascadeMetrics.h"
#include "donner/svg/renderer/GifEncoder.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererUtils.h"

#ifdef DONNER_GEODE_BACKEND_AVAILABLE
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/tests/HostTextureTestUtils.h"
#endif

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;
using testing::DoubleEq;
using testing::Eq;
using testing::Field;
using testing::Gt;
using testing::IsFalse;
using testing::IsTrue;
using testing::NotNull;
using testing::Optional;

std::vector<uint8_t> SolidRgba(int width, int height, std::array<uint8_t, 4> rgba) {
  std::vector<uint8_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
  for (size_t i = 0; i < pixels.size(); i += 4) {
    pixels[i] = rgba[0];
    pixels[i + 1] = rgba[1];
    pixels[i + 2] = rgba[2];
    pixels[i + 3] = rgba[3];
  }
  return pixels;
}

std::string MakeSolidGifDataUri(int width, int height,
                                const std::vector<std::array<uint8_t, 4>>& colors,
                                uint16_t delayCentiseconds, uint16_t loopCount = 0) {
  GifEncoder encoder({.width = width, .height = height, .loopCount = loopCount});
  for (const auto& color : colors) {
    const std::vector<uint8_t> frame = SolidRgba(width, height, color);
    EXPECT_TRUE(encoder.addFrame(frame, 0, delayCentiseconds));
  }
  return "data:image/gif;base64," + EncodeBase64Data(encoder.finish());
}

SVGDocument ParseOrDie(std::string_view source, SVGDocument::Settings settings = {}) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings, {}, std::move(settings));
  EXPECT_FALSE(parsed.hasError());
  return std::move(parsed.result());
}

RendererBitmap RenderSolidRect(int width, int height, std::string_view fill) {
  const std::string svg = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" +
                          std::to_string(width) + "\" height=\"" + std::to_string(height) +
                          "\"><rect width=\"" + std::to_string(width) + "\" height=\"" +
                          std::to_string(height) + "\" fill=\"" + std::string(fill) + "\"/></svg>";
  SVGDocument doc = ParseOrDie(svg);
  Renderer renderer;
  renderer.draw(doc);
  return renderer.takeSnapshot();
}

/// Counts every computed layout or transform component created or replaced in one registry.
class LayoutWork {
public:
  explicit LayoutWork(Registry& registry) : registry_(registry) {
    registry_.ctx().insert_or_assign(Count{});
    Connect<components::ComputedSizedElementComponent>();
    Connect<components::ComputedLocalTransformComponent>();
    Connect<components::ComputedAbsoluteTransformComponent>();
  }

  ~LayoutWork() {
    Disconnect<components::ComputedSizedElementComponent>();
    Disconnect<components::ComputedLocalTransformComponent>();
    Disconnect<components::ComputedAbsoluteTransformComponent>();
  }

  LayoutWork(const LayoutWork&) = delete;
  LayoutWork& operator=(const LayoutWork&) = delete;

  std::size_t count() const { return registry_.ctx().get<Count>().value; }

private:
  struct Count {
    std::size_t value = 0;
  };

  static void Increment(Registry& registry, Entity) { ++registry.ctx().get<Count>().value; }

  template <typename Component>
  void Connect() {
    registry_.on_construct<Component>().template connect<&LayoutWork::Increment>();
    registry_.on_update<Component>().template connect<&LayoutWork::Increment>();
  }

  template <typename Component>
  void Disconnect() {
    registry_.on_construct<Component>().template disconnect<&LayoutWork::Increment>();
    registry_.on_update<Component>().template disconnect<&LayoutWork::Increment>();
  }

  Registry& registry_;
};

struct PreparationWork {
  std::uint64_t sourceVersion = 0;
  Entity rootEntity = entt::null;
  std::uint64_t elementsCascaded = 0;
  std::size_t layoutComponents = 0;
  std::uint64_t fullRebuilds = 0;
  std::uint64_t retainedUpdates = 0;
  std::uint64_t instanceRebuilds = 0;

  bool operator==(const PreparationWork&) const = default;

  friend std::ostream& operator<<(std::ostream& os, const PreparationWork& work) {
    return os << "{sourceVersion=" << work.sourceVersion
              << ", elementsCascaded=" << work.elementsCascaded
              << ", layoutComponents=" << work.layoutComponents
              << ", fullRebuilds=" << work.fullRebuilds
              << ", retainedUpdates=" << work.retainedUpdates
              << ", instanceRebuilds=" << work.instanceRebuilds << "}";
  }
};

testing::Matcher<const PreparationWork&> SameWork(const PreparationWork& expected) {
  return testing::AllOf(
      Field("sourceVersion", &PreparationWork::sourceVersion, Eq(expected.sourceVersion)),
      Field("rootEntity", &PreparationWork::rootEntity, Eq(expected.rootEntity)),
      Field("elementsCascaded", &PreparationWork::elementsCascaded, Eq(expected.elementsCascaded)),
      Field("layoutComponents", &PreparationWork::layoutComponents, Eq(expected.layoutComponents)),
      Field("fullRebuilds", &PreparationWork::fullRebuilds, Eq(expected.fullRebuilds)),
      Field("retainedUpdates", &PreparationWork::retainedUpdates, Eq(expected.retainedUpdates)),
      Field("instanceRebuilds", &PreparationWork::instanceRebuilds, Eq(expected.instanceRebuilds)));
}

PreparationWork CaptureWork(SVGDocument& document, const LayoutWork& layout) {
  Registry& registry = document.registry();
  const auto& render = registry.ctx().get<components::RenderTreeState>();
  return PreparationWork{
      .sourceVersion = document.sourceVersion(),
      .rootEntity = registry.ctx().get<components::SVGDocumentContext>().rootEntity,
      .elementsCascaded =
          registry.ctx().get<components::StyleCascadeMetrics>().counters.elementsCascaded,
      .layoutComponents = layout.count(),
      .fullRebuilds = render.counters.fullRebuilds,
      .retainedUpdates = render.counters.retainedUpdates,
      .instanceRebuilds = render.counters.instanceRebuilds,
  };
}

TEST(GifInvalidationTest, MultiFrameGifAdvancesSeekAndRestartsWithoutPreparationWork) {
  const std::string dataUri =
      MakeSolidGifDataUri(8, 8, {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}}, 10, 0);
  const std::string svg =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"64\" height=\"64\">"
      "<style>.shape { fill: #3070c0 }</style>"
      "<rect class=\"shape\" x=\"20\" y=\"20\" width=\"20\" height=\"10\"/>"
      "<image id=\"gif\" x=\"0\" y=\"0\" width=\"8\" height=\"8\" href=\"" +
      dataUri + "\"/></svg>";

  SVGDocument document = ParseOrDie(svg);
  Renderer renderer;
  renderer.draw(document);
  LayoutWork layout(document.registry());
  const PreparationWork before = CaptureWork(document, layout);
  ASSERT_THAT(before.elementsCascaded, Gt(0u));

  const Entity gifEntity = document.querySelector("#gif")->entityHandle().entity();

  // Staying within frame 0 delay marks no invalidation.
  document.setTime(0.05);
  EXPECT_THAT(document.hasPendingRenderInvalidation(), IsFalse());

  // Advancing to frame 1 marks only ContentFrame and performs zero preparation work on draw.
  document.setTime(0.15);
  EXPECT_THAT(document.hasPendingRenderInvalidation(), IsTrue());
  const auto* dirty = document.registry().try_get<components::DirtyFlagsComponent>(gifEntity);
  ASSERT_THAT(dirty, NotNull());
  EXPECT_THAT(dirty->flags, Eq(components::DirtyFlagsComponent::ContentFrame));

  renderer.draw(document);
  EXPECT_THAT(document.hasPendingRenderInvalidation(), IsFalse());
  EXPECT_THAT(CaptureWork(document, layout), SameWork(before));

  // Coalesced setTime calls and large modular loop jump (100 cycles + 0.25s -> frame 2).
  document.setTime(0.25);
  document.setTime(0.35);
  document.setTime(30.25);
  EXPECT_THAT(document.hasPendingRenderInvalidation(), IsTrue());
  renderer.draw(document);
  EXPECT_THAT(CaptureWork(document, layout), SameWork(before));
  EXPECT_THAT(document.registry()
                  .get<components::LoadedImageComponent>(gifEntity)
                  .gifPlayback()
                  .displayedFrame,
              Eq(2u));

  // Hit testing between setTime and draw preserves pending invalidation and does zero work.
  document.setTime(0.05);
  EXPECT_THAT(document.hasPendingRenderInvalidation(), IsTrue());
  DonnerController hitTester(document);
  std::ignore = hitTester.findIntersecting(Vector2d(4, 4));
  EXPECT_THAT(document.hasPendingRenderInvalidation(), IsTrue());
  EXPECT_THAT(CaptureWork(document, layout), SameWork(before));
  renderer.draw(document);
  EXPECT_THAT(CaptureWork(document, layout), SameWork(before));
  EXPECT_THAT(document.registry()
                  .get<components::LoadedImageComponent>(gifEntity)
                  .gifPlayback()
                  .displayedFrame,
              Eq(0u));

  // Advance to frame 1 then restartAnimations() back to frame 0 with zero preparation work.
  document.setTime(0.15);
  renderer.draw(document);
  document.restartAnimations();
  EXPECT_THAT(document.hasPendingRenderInvalidation(), IsTrue());
  renderer.draw(document);
  EXPECT_THAT(CaptureWork(document, layout), SameWork(before));
  EXPECT_THAT(document.registry()
                  .get<components::LoadedImageComponent>(gifEntity)
                  .gifPlayback()
                  .displayedFrame,
              Eq(0u));
  // 5 frame-changing draws + 1 hit-test prepare traversing ContentFrameMarksAside.
  EXPECT_THAT(document.registry()
                  .ctx()
                  .get<components::RenderTreeState>()
                  .counters.contentFrameOnlyPrepares,
              Eq(6u));
}

TEST(GifInvalidationTest, PixelParityAcrossFramesAndPreFirstDrawSetTime) {
  const std::string dataUri =
      MakeSolidGifDataUri(8, 8, {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}}, 10, 0);
  const std::string svg =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\">"
      "<image x=\"0\" y=\"0\" width=\"8\" height=\"8\" href=\"" +
      dataUri + "\"/></svg>";

  const RendererBitmap expectedRed = RenderSolidRect(8, 8, "#ff0000");
  const RendererBitmap expectedGreen = RenderSolidRect(8, 8, "#00ff00");
  const RendererBitmap expectedBlue = RenderSolidRect(8, 8, "#0000ff");

  // Pre-first-draw setTime(0.15) renders frame 1 on the very first draw.
  {
    SVGDocument document = ParseOrDie(svg);
    document.setTime(0.15);
    Renderer renderer;
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedGreen, "gif_pre_first_draw_frame1",
                          PixelmatchIdentityParams());
  }

  // Forward, backward, and restart pixel parity.
  {
    SVGDocument document = ParseOrDie(svg);
    Renderer renderer;
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRed, "gif_parity_frame0",
                          PixelmatchIdentityParams());
    EXPECT_THAT(components::AnimationSystem().nextAnimationFrameTime(document.registry()),
                Optional(DoubleEq(0.1)));

    document.setTime(0.25);
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedBlue, "gif_parity_frame2",
                          PixelmatchIdentityParams());

    document.setTime(0.15);
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedGreen, "gif_parity_backward_frame1",
                          PixelmatchIdentityParams());

    document.restartAnimations();
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRed, "gif_parity_restart_frame0",
                          PixelmatchIdentityParams());
  }
}

TEST(GifInvalidationTest, SecureStaticAndSubDocumentKeepFrameZeroAndAnimatedHrefSwitches) {
  const std::string redGreenUri =
      MakeSolidGifDataUri(8, 8, {{255, 0, 0, 255}, {0, 255, 0, 255}}, 10, 0);
  const std::string blueYellowUri =
      MakeSolidGifDataUri(8, 8, {{0, 0, 255, 255}, {255, 255, 0, 255}}, 10, 0);
  const RendererBitmap expectedRed = RenderSolidRect(8, 8, "#ff0000");
  const RendererBitmap expectedYellow = RenderSolidRect(8, 8, "#ffff00");

  // SecureStatic mode renders frame 0 even after setTime.
  {
    SVGDocument::Settings settings;
    settings.processingMode = ProcessingMode::SecureStatic;
    SVGDocument document = ParseOrDie(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\">"
        "<image x=\"0\" y=\"0\" width=\"8\" height=\"8\" href=\"" +
            redGreenUri + "\"/></svg>",
        std::move(settings));
    Renderer renderer;
    renderer.draw(document);
    document.setTime(0.15);
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRed, "gif_secure_static_frame0",
                          PixelmatchIdentityParams());
  }

  // An SVG sub-document referenced by <image> is static, so its GIF stays on frame 0.
  {
    const std::string innerSvg =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\">"
        "<image x=\"0\" y=\"0\" width=\"8\" height=\"8\" href=\"" +
        redGreenUri + "\"/></svg>";
    const std::vector<uint8_t> innerBytes(innerSvg.begin(), innerSvg.end());
    const std::string innerUri = "data:image/svg+xml;base64," + EncodeBase64Data(innerBytes);
    SVGDocument outer = ParseOrDie(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\">"
        "<image x=\"0\" y=\"0\" width=\"8\" height=\"8\" href=\"" +
        innerUri + "\"/></svg>");
    Renderer renderer;
    renderer.draw(outer);
    outer.setTime(0.15);
    renderer.draw(outer);
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRed, "gif_subdocument_stays_frame0",
                          PixelmatchIdentityParams());
  }

  // Animated <set attributeName="href"> swaps to the second GIF and renders its frame at t=0.35s.
  {
    SVGDocument document = ParseOrDie(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\">"
        "<image x=\"0\" y=\"0\" width=\"8\" height=\"8\" href=\"" +
        redGreenUri + "\"><set attributeName=\"href\" to=\"" + blueYellowUri +
        "\" begin=\"0.2s\" dur=\"1s\"/></image></svg>");
    Renderer renderer;
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRed, "gif_set_href_before",
                          PixelmatchIdentityParams());

    document.setTime(0.35);
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedYellow, "gif_set_href_after",
                          PixelmatchIdentityParams());
  }
}

TEST(GifInvalidationTest, SharedGifTimelineSynchronizesMultipleImages) {
  const std::string dataUri =
      MakeSolidGifDataUri(4, 4, {{255, 0, 0, 255}, {0, 255, 0, 255}}, 10, 1);
  SVGDocument document = ParseOrDie(
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"4\">"
      "<image id=\"a\" x=\"0\" y=\"0\" width=\"4\" height=\"4\" href=\"" +
      dataUri +
      "\"/>"
      "<image id=\"b\" x=\"4\" y=\"0\" width=\"4\" height=\"4\" href=\"" +
      dataUri + "\"/></svg>");
  const RendererBitmap expectedRed = RenderSolidRect(8, 4, "#ff0000");
  const RendererBitmap expectedGreen = RenderSolidRect(8, 4, "#00ff00");

  Renderer renderer;
  renderer.draw(document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRed, "shared_gif_t0",
                        PixelmatchIdentityParams());

  document.setTime(0.1);
  renderer.draw(document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), expectedGreen, "shared_gif_t01",
                        PixelmatchIdentityParams());

  document.setTime(0.3);
  renderer.draw(document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), expectedGreen, "shared_gif_t03_hold",
                        PixelmatchIdentityParams());

  document.restartAnimations();
  renderer.draw(document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRed, "shared_gif_restart",
                        PixelmatchIdentityParams());
}

/// A looping GIF of twelve 0.1 s frames on a 2048x2048 canvas. Each frame encodes one pixel, and
/// every decoded canvas counts 16 MiB against the decode budget. A comment pads the file, because
/// the loader limits decoded bytes per encoded byte.
std::vector<uint8_t> LargeCanvasGif() {
  std::vector<uint8_t> bytes = {'G',  'I', 'F', '8', '9', 'a', 0,   8, 0, 8,
                                0x80, 0,   0,   0,   0,   0,   255, 0, 0};
  const std::vector<uint8_t> loop = {0x21, 0xFF, 11,  'N', 'E', 'T', 'S', 'C', 'A', 'P',
                                     'E',  '2',  '.', '0', 3,   1,   0,   0,   0};
  const std::vector<uint8_t> frame = {0x21, 0xF9, 4, 0, 10, 0, 0, 0, 0x2C, 0, 0, 0,
                                      0,    1,    0, 1, 0,  0, 2, 2, 0x44, 1, 0};
  bytes.insert(bytes.end(), loop.begin(), loop.end());
  bytes.insert(bytes.end(), {0x21, 0xFE});
  for (int block = 0; block < 200; ++block) {
    bytes.insert(bytes.end(), 256, 0xFF);  // A 255-byte sub-block after its size byte.
  }
  bytes.push_back(0);
  for (int i = 0; i < 12; ++i) {
    bytes.insert(bytes.end(), frame.begin(), frame.end());
  }
  bytes.push_back(0x3B);
  return bytes;
}

/// Preparing ahead of a draw decodes no more GIF frames for that draw than drawing alone.
TEST(GifInvalidationTest, PreparationAheadOfDrawSharesTheDecodeBudget) {
  const std::string source =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"4\" height=\"4\">"
      "<set attributeName=\"viewBox\" to=\"0 0 2 2\" begin=\"1s\"/>"
      "<image id=\"gif\" width=\"2\" height=\"2\" href=\"data:image/gif;base64," +
      EncodeBase64Data(LargeCanvasGif()) + "\"/></svg>";
  const auto displayedFrames = [&](bool prepareAhead) {
    SVGDocument document = ParseOrDie(source);
    Renderer renderer;
    renderer.draw(document);
    document.setTime(1.15);
    std::vector<std::size_t> frames;
    for (int i = 0; i < 3; ++i) {
      if (prepareAhead) {
        ParseWarningSink warnings = ParseWarningSink::Disabled();
        EXPECT_TRUE(RendererUtils::prepareDocumentAheadOfDrawInterruptibly(document, warnings, {}));
      }
      renderer.draw(document);
      const auto& loaded =
          document.querySelector("#gif")->entityHandle().get<components::LoadedImageComponent>();
      frames.push_back(loaded.gifPlayback().displayedFrame);
    }
    return frames;
  };
  const std::vector<std::size_t> drawnAlone = displayedFrames(/*prepareAhead=*/false);
  EXPECT_THAT(drawnAlone.front(), testing::Lt(11u));
  EXPECT_THAT(displayedFrames(/*prepareAhead=*/true), testing::ElementsAreArray(drawnAlone));
}

/// A GIF that is behind its time stays marked for the next frame. When it is drawn directly and
/// through a pattern, preparing an edit ahead of the draw still prepares that frame once.
TEST(GifInvalidationTest, PreparationAheadOfDrawMarksHostsOnce) {
  SVGDocument document = ParseOrDie(
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"4\" height=\"4\" viewBox=\"0 0 4 4\">"
      "<image id=\"gif\" width=\"2\" height=\"2\" href=\"data:image/gif;base64," +
      EncodeBase64Data(LargeCanvasGif()) +
      "\"/><pattern id=\"p\" width=\"2\" height=\"2\" patternUnits=\"userSpaceOnUse\">"
      "<use href=\"#gif\"/></pattern><rect x=\"2\" width=\"2\" height=\"2\" fill=\"url(#p)\"/>"
      "</svg>");
  Renderer renderer;
  renderer.draw(document);
  document.setTime(1.15);
  renderer.draw(document);
  ASSERT_THAT(document.hasPendingRenderInvalidation(), IsTrue());

  document.svgElement().setAttribute("viewBox", "0 0 2 2");
  const auto preparations = [&] {
    const auto& counters = document.registry().ctx().get<components::RenderTreeState>().counters;
    return counters.fullRebuilds + counters.retainedUpdates;
  };
  const std::uint64_t before = preparations();
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  ASSERT_TRUE(RendererUtils::prepareDocumentAheadOfDrawInterruptibly(document, warnings, {}));
  renderer.draw(document);
  EXPECT_THAT(preparations() - before, Eq(1u));
}

/// A preparation whose draw is cancelled does not keep a later GIF frame on screen when the time
/// returns to the prepared one, whether by a seek or by a restart.
TEST(GifInvalidationTest, ReturningToAPreparedTimeShowsItsFrame) {
  const std::string image =
      "<image width=\"8\" height=\"8\" href=\"" +
      MakeSolidGifDataUri(8, 8, {{255, 0, 0, 255}, {0, 255, 0, 255}}, 10, 0) + "\"/>";
  const RendererBitmap expectedRed = RenderSolidRect(8, 8, "#ff0000");
  for (const bool animated : {false, true}) {
    for (const bool restart : {false, true}) {
      const std::string label = std::string(animated ? "animated" : "static") +
                                (restart ? "_document_restart" : "_document_seek");
      SCOPED_TRACE(label);
      SVGDocument document = ParseOrDie(
          "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\"><g id=\"extra\"/>" +
          std::string(animated ? "<set attributeName=\"viewBox\" to=\"0 0 4 4\" begin=\"9s\"/>" : "") +
          image + "</svg>");
      Renderer renderer;
      renderer.draw(document);
      ParseWarningSink warnings = ParseWarningSink::Disabled();
      ASSERT_TRUE(RendererUtils::prepareDocumentAheadOfDrawInterruptibly(document, warnings, {}));

      document.setTime(0.15);
      document.querySelector("#extra")->remove();
      std::ignore = DonnerController(document).findIntersecting(Vector2d(4, 4));

      if (restart) {
        document.restartAnimations();
      } else {
        document.setTime(0.0);
      }
      renderer.draw(document);
      CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRed, "gif_returned_" + label,
                            PixelmatchIdentityParams());
    }
  }
}

TEST(GifInvalidationTest, NextAnimationFrameTimeDoesNotDrainBudgetOnInlineSvgImage) {
  // Pad an inline SVG sub-document to ~256 KiB; polling nextAnimationFrameTime() 100 times would
  // drain > 25 MiB (past the 16 MiB default budget) if skipped SvgImageContent charged bytes.
  const std::string padding(256u * 1024u, ' ');
  const std::string innerSvg = "<svg xmlns='http://www.w3.org/2000/svg' width='4' height='4'>" +
                               padding + "<rect width='4' height='4' fill='#00ff00'/></svg>";
  const std::string dataUri =
      "data:image/svg+xml;base64," +
      EncodeBase64Data(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(innerSvg.data()),
                                                innerSvg.size()));
  SVGDocument document = ParseOrDie(
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"4\" height=\"4\">"
      "<image width=\"4\" height=\"4\" href=\"" +
      dataUri + "\"/></svg>");

  for (int i = 0; i < 100; ++i) {
    const auto next = document.withWriteAccess([](DocumentWriteAccess& access) {
      return components::AnimationSystem().nextAnimationFrameTime(access.registry());
    });
    EXPECT_THAT(next, Eq(std::nullopt));
  }

  Renderer renderer;
  renderer.draw(document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), RenderSolidRect(4, 4, "#00ff00"),
                        "inline_svg_image_after_schedule_polls", PixelmatchIdentityParams());
}

TEST(GifInvalidationTest, BlurredGifRerendersAcrossFramesWithoutPreparationWork) {
  const std::string dataUri =
      MakeSolidGifDataUri(8, 8, {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}}, 10, 0);
  const auto renderExpectedBlurredRect = [](std::string_view fill) {
    const std::string svg =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\">"
        "<defs><filter id=\"blur\" x=\"0\" y=\"0\" width=\"24\" height=\"24\" "
        "filterUnits=\"userSpaceOnUse\"><feGaussianBlur stdDeviation=\"2\"/></filter></defs>"
        "<rect width=\"24\" height=\"24\" fill=\"#101820\"/>"
        "<rect x=\"8\" y=\"8\" width=\"8\" height=\"8\" fill=\"" +
        std::string(fill) + "\" filter=\"url(#blur)\"/></svg>";
    SVGDocument doc = ParseOrDie(svg);
    Renderer renderer;
    renderer.draw(doc);
    return renderer.takeSnapshot();
  };

  const RendererBitmap expectedRed = renderExpectedBlurredRect("#ff0000");
  const RendererBitmap expectedGreen = renderExpectedBlurredRect("#00ff00");
  const RendererBitmap expectedBlue = renderExpectedBlurredRect("#0000ff");

  const std::array<std::string, 2> variants = {
      // Filter directly on <image>.
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\">"
      "<defs><filter id=\"blur\" x=\"0\" y=\"0\" width=\"24\" height=\"24\" "
      "filterUnits=\"userSpaceOnUse\"><feGaussianBlur stdDeviation=\"2\"/></filter></defs>"
      "<rect width=\"24\" height=\"24\" fill=\"#101820\"/>"
      "<image id=\"gif\" x=\"8\" y=\"8\" width=\"8\" height=\"8\" filter=\"url(#blur)\" href=\"" +
          dataUri + "\"/></svg>",
      // Filter on ancestor <g> wrapping <image>.
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\">"
      "<defs><filter id=\"blur\" x=\"0\" y=\"0\" width=\"24\" height=\"24\" "
      "filterUnits=\"userSpaceOnUse\"><feGaussianBlur stdDeviation=\"2\"/></filter></defs>"
      "<rect width=\"24\" height=\"24\" fill=\"#101820\"/>"
      "<g filter=\"url(#blur)\">"
      "<image id=\"gif\" x=\"8\" y=\"8\" width=\"8\" height=\"8\" href=\"" +
          dataUri + "\"/></g></svg>",
  };

  for (size_t i = 0; i < variants.size(); ++i) {
    SCOPED_TRACE(i == 0 ? "direct_image_blur" : "group_blur");
    SVGDocument document = ParseOrDie(variants[i]);
    Renderer renderer;
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRed, "blurred_gif_frame0",
                          PixelmatchIdentityParams());

    LayoutWork layout(document.registry());
    const PreparationWork before = CaptureWork(document, layout);

    document.setTime(0.15);
    renderer.draw(document);
    EXPECT_THAT(CaptureWork(document, layout), SameWork(before));
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedGreen, "blurred_gif_frame1",
                          PixelmatchIdentityParams());

    document.setTime(0.25);
    renderer.draw(document);
    EXPECT_THAT(CaptureWork(document, layout), SameWork(before));
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedBlue, "blurred_gif_frame2",
                          PixelmatchIdentityParams());

    document.restartAnimations();
    renderer.draw(document);
    EXPECT_THAT(CaptureWork(document, layout), SameWork(before));
    CompareBitmapToBitmap(renderer.takeSnapshot(), expectedRed, "blurred_gif_restarted",
                          PixelmatchIdentityParams());
  }
}

TEST(GifInvalidationTest, AnimatedBlurAndAnimatedGifAdvanceTogether) {
  const std::string dataUri =
      MakeSolidGifDataUri(8, 8, {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}}, 10, 0);
  const auto renderExpected = [](std::string_view fill, std::string_view stdDev) {
    const std::string svg =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\">"
        "<defs><filter id=\"blur\" x=\"0\" y=\"0\" width=\"24\" height=\"24\" "
        "filterUnits=\"userSpaceOnUse\"><feGaussianBlur stdDeviation=\"" +
        std::string(stdDev) +
        "\"/></filter></defs>"
        "<rect width=\"24\" height=\"24\" fill=\"#101820\"/>"
        "<rect x=\"8\" y=\"8\" width=\"8\" height=\"8\" fill=\"" +
        std::string(fill) + "\" filter=\"url(#blur)\"/></svg>";
    SVGDocument doc = ParseOrDie(svg);
    Renderer renderer;
    renderer.draw(doc);
    return renderer.takeSnapshot();
  };

  SVGDocument document = ParseOrDie(
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\">"
      "<defs><filter id=\"blur\" x=\"0\" y=\"0\" width=\"24\" height=\"24\" "
      "filterUnits=\"userSpaceOnUse\"><feGaussianBlur stdDeviation=\"0\">"
      "<animate attributeName=\"stdDeviation\" from=\"0\" to=\"3\" dur=\"0.3s\" fill=\"freeze\"/>"
      "</feGaussianBlur></filter></defs>"
      "<rect width=\"24\" height=\"24\" fill=\"#101820\"/>"
      "<image x=\"8\" y=\"8\" width=\"8\" height=\"8\" filter=\"url(#blur)\" href=\"" +
      dataUri + "\"/></svg>");

  Renderer renderer;
  renderer.draw(document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), renderExpected("#ff0000", "0"),
                        "animated_blur_gif_t0", PixelmatchIdentityParams());

  document.setTime(0.15);
  renderer.draw(document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), renderExpected("#00ff00", "1.5"),
                        "animated_blur_gif_t015", PixelmatchIdentityParams());

  document.setTime(0.25);
  renderer.draw(document);
  CompareBitmapToBitmap(renderer.takeSnapshot(), renderExpected("#0000ff", "2.5"),
                        "animated_blur_gif_t025", PixelmatchIdentityParams());
}

#ifdef DONNER_GEODE_BACKEND_AVAILABLE
TEST(GifInvalidationTest, GeodeReplacesResidentTextureOncePerFrameChangeWithZeroReadback) {
  const std::string dataUri =
      MakeSolidGifDataUri(8, 8, {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}}, 10, 0);
  SVGDocument document = ParseOrDie(
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\">"
      "<image x=\"0\" y=\"0\" width=\"8\" height=\"8\" href=\"" +
      dataUri + "\"/></svg>");

  std::shared_ptr<geode::GeodeDevice> device(geode::GeodeDevice::CreateHeadless());
  RendererGeode renderer(device);
  renderer.draw(document);

  test::DeviceTextureUploadCounter uploads(*device);
  (void)device->consumeReadbackStats();
  (void)uploads.consumeTextureWriteBytes();

  // Staying on frame 0 uploads zero textures and performs zero readbacks.
  document.setTime(0.05);
  renderer.draw(document);
  EXPECT_THAT(device->consumeReadbackStats().count, Eq(0));
  EXPECT_THAT(uploads.consumeTextureWriteBytes(), Eq(0u));

  // Advancing to frame 1 uploads exactly one 8x8 RGBA texture (256 bytes) with zero readbacks.
  document.setTime(0.15);
  renderer.draw(document);
  EXPECT_THAT(device->consumeReadbackStats().count, Eq(0));
  EXPECT_THAT(uploads.consumeTextureWriteBytes(), Eq(8u * 8u * 4u));
}
#endif

}  // namespace
}  // namespace donner::svg
