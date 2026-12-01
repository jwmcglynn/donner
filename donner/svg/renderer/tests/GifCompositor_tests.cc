/// @file
/// Compositor coverage for animated GIF `<image>` elements: advancing a GIF frame matches a full
/// render across direct `<image>`, promoted layers, `<defs>` + `<use>`, nested `<use>`,
/// `<pattern>`, `<mask>`, `<marker>`, and `<feImage>`, while leaving unrelated segments and
/// promoted layers untouched.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/encoding/Base64.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVG.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/renderer/GifEncoder.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererDriver.h"

namespace donner::svg {
namespace {

using compositor::CompositorController;
using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;
using testing::Eq;
using testing::Ge;
using testing::IsTrue;
using testing::Ne;

const RenderViewport kViewport{.size = Vector2d(32, 16)};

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

std::string ThreeFrameGifUri() {
  GifEncoder encoder({.width = 4, .height = 4, .loopCount = 0});
  for (const std::array<uint8_t, 4> color :
       {std::array<uint8_t, 4>{220, 40, 40, 255}, {40, 200, 40, 255}, {40, 80, 220, 255}}) {
    const std::vector<uint8_t> frame = SolidRgba(4, 4, color);
    EXPECT_TRUE(encoder.addFrame(frame, 0, 10));
  }
  return "data:image/gif;base64," + EncodeBase64Data(encoder.finish());
}

std::string GifImageTag(std::string_view extraAttrs = "x='2' y='2' width='4' height='4'") {
  return "<image id='gif' " + std::string(extraAttrs) + " href='" + ThreeFrameGifUri() + "'/>";
}

std::optional<SVGDocument> Parse(std::string_view body) {
  const std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg' width='32' height='16'>"
      "<rect width='32' height='16' fill='#3070c0'/>" +
      std::string(body) + "</svg>";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Parse error: " << parsed.error();
    return std::nullopt;
  }
  return std::move(parsed.result());
}

Entity EntityOf(SVGDocument& document, std::string_view id) {
  std::optional<SVGElement> element = document.querySelector("#" + std::string(id));
  EXPECT_THAT(element.has_value(), IsTrue()) << "no #" << id;
  return element ? element->entityHandle().entity() : Entity(entt::null);
}

enum class Oracle {
  FullRender,
  FreshCompositor,
};

RendererBitmap CompositeFreshAtTime(std::string_view body,
                                    std::initializer_list<std::string_view> promoted, double time) {
  std::optional<SVGDocument> document = Parse(body);
  if (!document) {
    return {};
  }
  document->setTime(time);
  Renderer renderer;
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  for (std::string_view id : promoted) {
    compositor.promoteEntity(EntityOf(*document, id));
  }
  compositor.renderFrame(kViewport);
  return renderer.takeSnapshot();
}

void ExpectGifFramesComposited(std::string_view body,
                               std::initializer_list<std::string_view> promoted,
                               std::string_view label, Oracle oracle = Oracle::FullRender) {
  std::optional<SVGDocument> document = Parse(body);
  ASSERT_THAT(document.has_value(), IsTrue());

  Renderer renderer;
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  for (std::string_view id : promoted) {
    compositor.promoteEntity(EntityOf(*document, id));
  }
  compositor.renderFrame(kViewport);
  ASSERT_THAT(compositor.layerCount(), Ge(promoted.size()));

  RendererDriver reference(renderer);
  for (const double time : {0.0, 0.15, 0.25}) {
    SCOPED_TRACE(time);
    document->setTime(time);
    compositor.renderFrame(kViewport);
    const RendererBitmap composited = renderer.takeSnapshot();
    if (oracle == Oracle::FreshCompositor) {
      CompareBitmapToBitmap(composited, CompositeFreshAtTime(body, promoted, time), label,
                            PixelmatchIdentityParams());
      continue;
    }
    reference.draw(*document);
    CompareBitmapToBitmap(composited, renderer.takeSnapshot(), label, PixelmatchIdentityParams());
  }
}

constexpr std::string_view kDivider = "<rect id='divider' x='12' y='10' width='4' height='4'/>";

TEST(GifCompositorTests, DirectStaticSegment) {
  ExpectGifFramesComposited(GifImageTag(), {}, "gif_compositor_static_segment");
}

TEST(GifCompositorTests, PromotedGifLayer) {
  const std::string body =
      "<defs><filter id='noop' x='0' y='0' width='32' height='16' filterUnits='userSpaceOnUse'>"
      "<feOffset dx='0' dy='0'/></filter></defs>"
      "<g id='gifLayer' filter='url(#noop)'>" +
      GifImageTag() + "</g>" + std::string(kDivider);
  std::optional<SVGDocument> document = Parse(body);
  ASSERT_THAT(document.has_value(), IsTrue());

  Renderer renderer;
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  compositor.promoteEntity(EntityOf(*document, "divider"));
  compositor.renderFrame(kViewport);
  compositor.renderFrame(kViewport);
  ASSERT_THAT(compositor.layerCount(), Ge(2u));

  const auto layersBefore =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
  ASSERT_THAT(layersBefore.size(), Ge(2u));
  const Entity dividerEntity = EntityOf(*document, "divider");
  const Entity gifLayerEntity = EntityOf(*document, "gifLayer");

  document->setTime(0.15);
  compositor.renderFrame(kViewport);
  const RendererBitmap composited = renderer.takeSnapshot();
  const auto layersAfter =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
  ASSERT_THAT(layersAfter.size(), Eq(layersBefore.size()));
  for (std::size_t i = 0; i < layersAfter.size(); ++i) {
    if (layersAfter[i].entity == dividerEntity) {
      EXPECT_THAT(layersAfter[i].rasterizeCount, Eq(layersBefore[i].rasterizeCount))
          << "unrelated promoted divider layer must not re-rasterize";
    } else if (layersAfter[i].entity == gifLayerEntity) {
      EXPECT_THAT(layersAfter[i].rasterizeCount, Ne(layersBefore[i].rasterizeCount))
          << "promoted GIF layer must re-rasterize on frame change";
    }
  }

  RendererDriver reference(renderer);
  reference.draw(*document);
  CompareBitmapToBitmap(composited, renderer.takeSnapshot(), "gif_compositor_promoted_layer",
                        PixelmatchIdentityParams());
}

TEST(GifCompositorTests, DefsImageWithUseCopiesAndTargetedInvalidation) {
  std::optional<SVGDocument> document =
      Parse("<rect x='1' y='10' width='4' height='4' fill='yellow'/><defs>" + GifImageTag() +
            "</defs>" + std::string(kDivider) +
            "<use id='copy' href='#gif' x='20'/><rect id='other' x='26' y='10' width='4' "
            "height='4' fill='white'/><rect x='1' y='1' width='2' height='2' fill='black'/>");
  ASSERT_THAT(document.has_value(), IsTrue());

  Renderer renderer;
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  compositor.promoteEntity(EntityOf(*document, "divider"));
  compositor.promoteEntity(EntityOf(*document, "other"));
  compositor.renderFrame(kViewport);
  compositor.renderFrame(kViewport);

  const auto segmentsBefore = compositor.snapshotSegmentInspectorRows();
  const auto layersBefore =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
  ASSERT_THAT(segmentsBefore.size(), Eq(3u));
  ASSERT_THAT(layersBefore.size(), Eq(2u));

  document->setTime(0.15);
  compositor.renderFrame(kViewport);
  const RendererBitmap composited = renderer.takeSnapshot();
  const auto segmentsAfter = compositor.snapshotSegmentInspectorRows();
  const auto layersAfter =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);

  EXPECT_THAT(segmentsAfter[0].generation, Eq(segmentsBefore[0].generation))
      << "unrelated segment before divider must not re-rasterize";
  EXPECT_THAT(segmentsAfter[1].generation, Ne(segmentsBefore[1].generation))
      << "segment with <use> copy must re-rasterize";
  EXPECT_THAT(segmentsAfter[2].generation, Eq(segmentsBefore[2].generation))
      << "unrelated segment after last layer must not re-rasterize";
  ASSERT_THAT(layersAfter.size(), Eq(layersBefore.size()));
  for (std::size_t i = 0; i < layersAfter.size(); ++i) {
    EXPECT_THAT(layersAfter[i].rasterizeCount, Eq(layersBefore[i].rasterizeCount))
        << "unrelated promoted layer " << i << " must not re-rasterize";
  }

  RendererDriver reference(renderer);
  reference.draw(*document);
  CompareBitmapToBitmap(composited, renderer.takeSnapshot(), "gif_compositor_targeted",
                        PixelmatchIdentityParams());
}

TEST(GifCompositorTests, UnreferencedDefsGifDoesNotRasterizeSegments) {
  std::optional<SVGDocument> document =
      Parse("<defs>" + GifImageTag() +
            "</defs><rect x='2' y='2' width='8' height='8' fill='red'/>" + std::string(kDivider));
  ASSERT_THAT(document.has_value(), IsTrue());

  Renderer renderer;
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  compositor.promoteEntity(EntityOf(*document, "divider"));
  compositor.renderFrame(kViewport);
  compositor.renderFrame(kViewport);
  const auto segmentsBefore = compositor.snapshotSegmentInspectorRows();
  const auto layersBefore =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
  ASSERT_THAT(layersBefore.size(), Ge(1u));

  document->setTime(0.15);
  compositor.renderFrame(kViewport);
  const auto segmentsAfter = compositor.snapshotSegmentInspectorRows();
  const auto layersAfter =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
  ASSERT_THAT(segmentsAfter.size(), Eq(segmentsBefore.size()));
  for (std::size_t i = 0; i < segmentsAfter.size(); ++i) {
    EXPECT_THAT(segmentsAfter[i].generation, Eq(segmentsBefore[i].generation));
  }
  ASSERT_THAT(layersAfter.size(), Eq(layersBefore.size()));
  for (std::size_t i = 0; i < layersAfter.size(); ++i) {
    EXPECT_THAT(layersAfter[i].rasterizeCount, Eq(layersBefore[i].rasterizeCount));
  }
}

TEST(GifCompositorTests, NestedUseChain) {
  ExpectGifFramesComposited("<defs>" + GifImageTag() +
                                "<g id='inner'><use href='#gif'/></g></defs>" +
                                std::string(kDivider) + "<use href='#inner' x='16'/>",
                            {"divider"}, "gif_compositor_nested_use");
}

TEST(GifCompositorTests, PatternContainingGif) {
  ExpectGifFramesComposited(
      "<defs><pattern id='pat' width='4' height='4' patternUnits='userSpaceOnUse'>" +
          GifImageTag("x='0' y='0' width='4' height='4'") +
          "</pattern></defs><rect x='2' y='2' width='12' height='12' fill='url(#pat)'/>",
      {}, "gif_compositor_pattern");
}

TEST(GifCompositorTests, MaskContainingGif) {
  ExpectGifFramesComposited(
      "<defs><mask id='m'>" + GifImageTag("x='2' y='2' width='8' height='8'") + "</mask></defs>" +
          std::string(kDivider) +
          "<rect x='2' y='2' width='8' height='8' fill='white' mask='url(#m)'/>",
      {"divider"}, "gif_compositor_mask", Oracle::FreshCompositor);
}

TEST(GifCompositorTests, MarkerContainingGif) {
  ExpectGifFramesComposited(
      "<defs><marker id='mk' markerWidth='6' markerHeight='6' refX='2' refY='2'>" +
          GifImageTag("x='0' y='0' width='4' height='4'") +
          "</marker></defs><path d='M 4 8 L 24 8' stroke='white' marker-end='url(#mk)'/>",
      {}, "gif_compositor_marker");
}

TEST(GifCompositorTests, FeImageReferencingGif) {
  ExpectGifFramesComposited(
      "<defs>" + GifImageTag("x='2' y='2' width='8' height='8'") +
          "<filter id='f' x='0' y='0' width='32' height='16' filterUnits='userSpaceOnUse'>"
          "<feImage href='#gif' x='2' y='2' width='8' height='8'/></filter></defs>"
          "<rect x='2' y='2' width='8' height='8' filter='url(#f)'/>",
      {}, "gif_compositor_fe_image");
}

TEST(GifCompositorTests, FrameChangeSurvivesHitTestBeforeComposite) {
  std::optional<SVGDocument> document = Parse(GifImageTag() + std::string(kDivider));
  ASSERT_THAT(document.has_value(), IsTrue());

  Renderer renderer;
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  compositor.promoteEntity(EntityOf(*document, "divider"));
  compositor.renderFrame(kViewport);

  document->setTime(0.15);
  DonnerController hitTester(*document);
  std::ignore = hitTester.findIntersecting(Vector2d(3, 3));
  EXPECT_THAT(document->hasPendingRenderInvalidation(), IsTrue());

  compositor.renderFrame(kViewport);
  const RendererBitmap composited = renderer.takeSnapshot();
  RendererDriver reference(renderer);
  reference.draw(*document);
  CompareBitmapToBitmap(composited, renderer.takeSnapshot(), "gif_compositor_hit_test",
                        PixelmatchIdentityParams());
}

TEST(GifCompositorTests, BlurredGifDirectLayerGroupLayerFeImageAndDeferredWarmup) {
  const std::string blurDef =
      "<defs><filter id='blur' x='0' y='0' width='32' height='16' filterUnits='userSpaceOnUse'>"
      "<feGaussianBlur stdDeviation='1.5'/></filter></defs>";

  // 1. Filter directly on <image> (auto-promoted mandatory filter layer) + unrelated promoted
  // layer.
  {
    SCOPED_TRACE("direct_image_blur_layer");
    const std::string body = blurDef +
                             GifImageTag("x='4' y='4' width='6' height='6' filter='url(#blur)'") +
                             std::string(kDivider);
    std::optional<SVGDocument> document = Parse(body);
    ASSERT_THAT(document.has_value(), IsTrue());

    Renderer renderer;
    CompositorController compositor(*document, renderer);
    compositor.renderFrame(kViewport);
    compositor.promoteEntity(EntityOf(*document, "divider"));
    compositor.renderFrame(kViewport);
    compositor.renderFrame(kViewport);
    ASSERT_THAT(compositor.layerCount(), Ge(2u));

    const auto layersBefore =
        compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
    const Entity dividerEntity = EntityOf(*document, "divider");
    const Entity gifEntity = EntityOf(*document, "gif");

    RendererDriver reference(renderer);
    for (const double time : {0.15, 0.25}) {
      SCOPED_TRACE(time);
      document->setTime(time);
      compositor.renderFrame(kViewport);
      const RendererBitmap composited = renderer.takeSnapshot();
      reference.draw(*document);
      CompareBitmapToBitmap(composited, renderer.takeSnapshot(), "gif_compositor_direct_blur_layer",
                            PixelmatchIdentityParams());
    }

    const auto layersAfter =
        compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
    ASSERT_THAT(layersAfter.size(), Eq(layersBefore.size()));
    for (std::size_t i = 0; i < layersAfter.size(); ++i) {
      if (layersAfter[i].entity == dividerEntity) {
        EXPECT_THAT(layersAfter[i].rasterizeCount, Eq(layersBefore[i].rasterizeCount))
            << "unrelated promoted divider layer must not re-rasterize";
      } else if (layersAfter[i].entity == gifEntity) {
        EXPECT_THAT(layersAfter[i].rasterizeCount, Ne(layersBefore[i].rasterizeCount))
            << "blurred GIF layer must re-rasterize on frame change";
      }
    }
  }

  // 2. Filter on ancestor <g> wrapping <image>.
  {
    SCOPED_TRACE("group_blur_layer");
    const std::string body = blurDef + "<g id='blurGroup' filter='url(#blur)'>" +
                             GifImageTag("x='4' y='4' width='6' height='6'") + "</g>" +
                             std::string(kDivider);
    ExpectGifFramesComposited(body, {"divider"}, "gif_compositor_group_blur_layer");
  }

  // 3. <feImage href='#gif'> piped into <feGaussianBlur>.
  {
    SCOPED_TRACE("fe_image_blur_layer");
    const std::string body =
        "<defs>" + GifImageTag("x='4' y='4' width='6' height='6'") +
        "<filter id='feBlur' x='0' y='0' width='32' height='16' filterUnits='userSpaceOnUse'>"
        "<feImage href='#gif' x='4' y='4' width='6' height='6' result='src'/>"
        "<feGaussianBlur in='src' stdDeviation='1.5'/></filter></defs>"
        "<rect x='4' y='4' width='6' height='6' filter='url(#feBlur)'/>" +
        std::string(kDivider);
    ExpectGifFramesComposited(body, {"divider"}, "gif_compositor_fe_image_blur");
  }

  // 4. Deferred first-frame warmup path (EditorShell / RenderWorker configuration).
  {
    SCOPED_TRACE("deferred_warmup_blur");
    const std::string body = blurDef +
                             GifImageTag("x='4' y='4' width='6' height='6' filter='url(#blur)'") +
                             std::string(kDivider);
    std::optional<SVGDocument> document = Parse(body);
    ASSERT_THAT(document.has_value(), IsTrue());

    compositor::CompositorConfig config;
    config.deferFirstFrameWarmup = true;
    Renderer renderer;
    CompositorController compositor(*document, renderer, config);
    compositor.renderFrame(kViewport);
    if (compositor.hasPendingFirstFrameWarmup()) {
      compositor::CancellationToken token;
      EXPECT_THAT(compositor.warmPendingFirstFrameCaches(token), IsTrue());
    }

    RendererDriver reference(renderer);
    for (const double time : {0.15, 0.25}) {
      document->setTime(time);
      compositor.renderFrame(kViewport);
      const RendererBitmap composited = renderer.takeSnapshot();
      reference.draw(*document);
      CompareBitmapToBitmap(composited, renderer.takeSnapshot(),
                            "gif_compositor_deferred_warmup_blur", PixelmatchIdentityParams());
    }
  }
}

}  // namespace
}  // namespace donner::svg
