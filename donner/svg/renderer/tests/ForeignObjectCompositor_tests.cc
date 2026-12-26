/// @file
/// A frame bound to a `<foreignObject>` reaches the compositor's output: after a new frame is
/// bound, the composited frame matches a full render of the document, wherever the element and
/// the instances that copy it sit among the static segments and promoted layers.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/components/resources/RenderTargetComponent.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererDriver.h"

#ifdef DONNER_GEODE_BACKEND_AVAILABLE
#include "donner/svg/renderer/GeodeHostTexture.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/tests/HostTextureTestUtils.h"
#endif

namespace donner::svg {
namespace {

using compositor::CompositorController;
using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;
using testing::Eq;
using testing::Ge;
using testing::IsFalse;
using testing::IsTrue;

const RenderViewport kViewport{.size = Vector2d(32, 16)};

/// A 4x3 opaque frame filled with (\p red, \p green, 40).
RendererImage Frame(std::uint8_t red, std::uint8_t green) {
  RendererBitmap bitmap;
  bitmap.dimensions = Vector2i(4, 3);
  bitmap.rowBytes = 16;
  bitmap.alphaType = AlphaType::Unpremultiplied;
  for (int i = 0; i < 12; ++i) {
    bitmap.pixels.insert(bitmap.pixels.end(), {red, green, 40, 255});
  }
  return RendererImage(std::move(bitmap));
}

/// Parses the 32x16 document \p body.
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

/// The entity of the element with id \p id in \p document.
Entity EntityOf(SVGDocument& document, std::string_view id) {
  std::optional<SVGElement> element = document.querySelector("#" + std::string(id));
  EXPECT_THAT(element.has_value(), IsTrue()) << "no #" << id;
  return element ? element->entityHandle().entity() : Entity(entt::null);
}

/**
 * Composites \p body with frame A bound to `#fo` and the elements \p promoted promoted, binds frame
 * B, composites again, and compares each composited frame with a full render of the same document.
 *
 * @param body Document content.
 * @param promoted Ids of the elements to promote to their own layers.
 * @param label Comparison label.
 */
void ExpectNewFrameComposited(std::string_view body,
                              std::initializer_list<std::string_view> promoted,
                              std::string_view label) {
  std::optional<SVGDocument> document = Parse(body);
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = document->querySelector("#fo")->cast<SVGForeignObjectElement>();
  ASSERT_THAT(element.setRenderTarget(Frame(200, 40)), IsTrue());

  Renderer renderer;
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  for (std::string_view id : promoted) {
    compositor.promoteEntity(EntityOf(*document, id));
  }
  compositor.renderFrame(kViewport);
  ASSERT_THAT(compositor.layerCount(), Ge(promoted.size()));

  RendererDriver reference(renderer);
  for (const auto& [red, green] : {std::pair<std::uint8_t, std::uint8_t>(200, 40), {40, 200}}) {
    SCOPED_TRACE(testing::Message() << "frame " << int(red) << "," << int(green));
    ASSERT_THAT(element.setRenderTarget(Frame(red, green)), IsTrue());
    compositor.renderFrame(kViewport);
    const RendererBitmap composited = renderer.takeSnapshot();
    reference.draw(*document);
    CompareBitmapToBitmap(composited, renderer.takeSnapshot(), label, PixelmatchIdentityParams());
  }
}

constexpr std::string_view kElement = "<foreignObject id='fo' x='2' y='2' width='4' height='3'/>";
constexpr std::string_view kDivider = "<rect id='divider' x='12' y='10' width='4' height='4'/>";

TEST(ForeignObjectCompositorTests, ElementInStaticSegment) {
  ExpectNewFrameComposited(std::string(kElement) + std::string(kDivider), {"divider"},
                           "foreign_object_compositor_segment");
}

TEST(ForeignObjectCompositorTests, ElementInItsOwnLayer) {
  ExpectNewFrameComposited(std::string(kElement) + std::string(kDivider), {"fo"},
                           "foreign_object_compositor_layer");
}

TEST(ForeignObjectCompositorTests, UseCopyInAnotherSegment) {
  // The promoted divider splits the static content: the element and its copy are in different
  // segments.
  ExpectNewFrameComposited(
      std::string(kElement) + std::string(kDivider) + "<use id='copy' href='#fo' x='20'/>",
      {"divider"}, "foreign_object_compositor_use_segment");
}

TEST(ForeignObjectCompositorTests, UseCopyInItsOwnLayer) {
  ExpectNewFrameComposited(
      std::string(kElement) + std::string(kDivider) + "<use id='copy' href='#fo' x='20'/>",
      {"copy"}, "foreign_object_compositor_use_layer");
}

TEST(ForeignObjectCompositorTests, ElementOnlyInDefs) {
  ExpectNewFrameComposited("<defs>" + std::string(kElement) + "</defs>" + std::string(kDivider) +
                               "<use id='copy' href='#fo' x='20'/>",
                           {"divider"}, "foreign_object_compositor_defs");
}

TEST(ForeignObjectCompositorTests, PatternContent) {
  ExpectNewFrameComposited(
      "<defs><pattern id='p' patternUnits='userSpaceOnUse' width='8' "
      "height='8'>" +
          std::string(kElement) + "</pattern></defs>" + std::string(kDivider) +
          "<rect id='painted' x='18' y='2' width='12' height='12' "
          "fill='url(#p)'/>",
      {"divider"}, "foreign_object_compositor_pattern");
}

/// A frame bound to an element drawn at (20, 4) through the reference that \p host makes.
constexpr std::string_view kReferencedElement =
    "<foreignObject id='fo' x='20' y='4' width='6' height='4'/>";

TEST(ForeignObjectCompositorTests, NestedUseChain) {
  ExpectNewFrameComposited("<defs>" + std::string(kElement) +
                               "<use id='inner' href='#fo' x='4'/></defs>" + std::string(kDivider) +
                               "<use id='copy' href='#inner' x='16'/>",
                           {"divider"}, "foreign_object_compositor_nested_use");
}

TEST(ForeignObjectCompositorTests, MaskContent) {
  ExpectNewFrameComposited(
      "<mask id='m' maskUnits='userSpaceOnUse' x='0' y='0' width='32' "
      "height='16'>" +
          std::string(kReferencedElement) + "</mask>" + std::string(kDivider) +
          "<rect id='masked' x='18' y='2' width='12' height='12' "
          "fill='yellow' mask='url(#m)'/>",
      {"divider"}, "foreign_object_compositor_mask");
}

TEST(ForeignObjectCompositorTests, UserSpaceOnUseMaskPlainRectMatchesFullRender) {
  std::optional<SVGDocument> document = Parse(
      "<mask id='m' maskUnits='userSpaceOnUse' x='0' y='0' width='32' height='16'>"
      "<rect x='20' y='4' width='6' height='4' fill='#28c828'/></mask>" +
      std::string(kDivider) +
      "<rect id='masked' x='18' y='2' width='12' height='12' fill='yellow' mask='url(#m)'/>");
  ASSERT_THAT(document.has_value(), IsTrue());

  Renderer renderer;
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  compositor.promoteEntity(EntityOf(*document, "divider"));
  compositor.renderFrame(kViewport);
  ASSERT_THAT(compositor.layerCount(), Ge(1u));
  const RendererBitmap composited = renderer.takeSnapshot();

  RendererDriver reference(renderer);
  reference.draw(*document);
  CompareBitmapToBitmap(composited, renderer.takeSnapshot(), "compositor_userspace_mask_plain_rect",
                        PixelmatchIdentityParams());
}

TEST(ForeignObjectCompositorTests, BoundFramePromotesElementAndFastPathRedrawsOnlyItsLayer) {
  std::optional<SVGDocument> document =
      Parse("<rect x='1' y='10' width='4' height='4' fill='yellow'/>" + std::string(kElement) +
            std::string(kDivider) + "<rect x='26' y='10' width='4' height='4' fill='white'/>");
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = document->querySelector("#fo")->cast<SVGForeignObjectElement>();
  ASSERT_THAT(element.setRenderTarget(Frame(200, 40)), IsTrue());
  const Entity foEntity = EntityOf(*document, "fo");
  const Entity dividerEntity = EntityOf(*document, "divider");

  Renderer renderer;
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  compositor.promoteEntity(dividerEntity);
  compositor.renderFrame(kViewport);
  compositor.renderFrame(kViewport);

  const auto layersBefore =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
  const auto segmentsBefore = compositor.snapshotSegmentInspectorRows();
  ASSERT_THAT(layersBefore.size(), Eq(2u));
  const auto findLayerRow = [](const auto& rows, Entity entity) {
    return std::find_if(rows.begin(), rows.end(),
                        [entity](const auto& row) { return row.entity == entity; });
  };
  const auto foBeforeIt = findLayerRow(layersBefore, foEntity);
  const auto dividerBeforeIt = findLayerRow(layersBefore, dividerEntity);
  ASSERT_THAT(foBeforeIt, testing::Ne(layersBefore.end()));
  ASSERT_THAT(dividerBeforeIt, testing::Ne(layersBefore.end()));
  const auto countersBefore = compositor.fastPathCountersForTesting();

  ASSERT_THAT(element.setRenderTarget(Frame(40, 200)), IsTrue());
  compositor.renderFrame(kViewport);
  const RendererBitmap composited = renderer.takeSnapshot();

  const auto countersAfter = compositor.fastPathCountersForTesting();
  EXPECT_THAT(countersAfter.fastPathFrames, Eq(countersBefore.fastPathFrames + 1u));
  EXPECT_THAT(countersAfter.slowPathFramesWithDirty, Eq(countersBefore.slowPathFramesWithDirty));

  const auto layersAfter =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
  const auto segmentsAfter = compositor.snapshotSegmentInspectorRows();
  const auto foAfterIt = findLayerRow(layersAfter, foEntity);
  const auto dividerAfterIt = findLayerRow(layersAfter, dividerEntity);
  ASSERT_THAT(foAfterIt, testing::Ne(layersAfter.end()));
  ASSERT_THAT(dividerAfterIt, testing::Ne(layersAfter.end()));
  EXPECT_THAT(foAfterIt->rasterizeCount, Eq(foBeforeIt->rasterizeCount + 1u));
  EXPECT_THAT(dividerAfterIt->rasterizeCount, Eq(dividerBeforeIt->rasterizeCount));
  ASSERT_THAT(segmentsAfter.size(), Eq(segmentsBefore.size()));
  for (std::size_t i = 0; i < segmentsAfter.size(); ++i) {
    EXPECT_THAT(segmentsAfter[i].generation, Eq(segmentsBefore[i].generation))
        << "segment " << i << " must not redraw for a promoted foreignObject frame";
  }

  RendererDriver reference(renderer);
  reference.draw(*document);
  CompareBitmapToBitmap(composited, renderer.takeSnapshot(),
                        "foreign_object_compositor_promoted_fast_path", PixelmatchIdentityParams());

  element.clearRenderTarget();
  compositor.renderFrame(kViewport);
  const RendererBitmap cleared = renderer.takeSnapshot();
  EXPECT_THAT(compositor.layerCount(), Eq(1u));
  reference.draw(*document);
  CompareBitmapToBitmap(cleared, renderer.takeSnapshot(),
                        "foreign_object_compositor_cleared_demotes", PixelmatchIdentityParams());
}

TEST(ForeignObjectCompositorTests, AutoPromoteAnimationsDisabledKeepsBoundFrameOnSlowPath) {
  std::optional<SVGDocument> document = Parse(std::string(kElement) + std::string(kDivider));
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = document->querySelector("#fo")->cast<SVGForeignObjectElement>();
  ASSERT_THAT(element.setRenderTarget(Frame(200, 40)), IsTrue());

  Renderer renderer;
  CompositorController compositor(*document, renderer,
                                  compositor::CompositorConfig{.autoPromoteAnimations = false});
  compositor.renderFrame(kViewport);
  compositor.promoteEntity(EntityOf(*document, "divider"));
  compositor.renderFrame(kViewport);
  EXPECT_THAT(compositor.layerCount(), Eq(1u));
  const auto countersBefore = compositor.fastPathCountersForTesting();

  ASSERT_THAT(element.setRenderTarget(Frame(40, 200)), IsTrue());
  compositor.renderFrame(kViewport);
  const RendererBitmap composited = renderer.takeSnapshot();
  const auto countersAfter = compositor.fastPathCountersForTesting();
  EXPECT_THAT(countersAfter.slowPathFramesWithDirty,
              Eq(countersBefore.slowPathFramesWithDirty + 1u));
  EXPECT_THAT(countersAfter.fastPathFrames, Eq(countersBefore.fastPathFrames));

  RendererDriver reference(renderer);
  reference.draw(*document);
  CompareBitmapToBitmap(composited, renderer.takeSnapshot(),
                        "foreign_object_compositor_no_auto_promote", PixelmatchIdentityParams());
}

TEST(ForeignObjectCompositorTests, BoundFrameUnderCompositingAncestorOrDrawnContentIsNotPromoted) {
  {
    std::optional<SVGDocument> document =
        Parse("<g id='group' opacity='0.5'>" + std::string(kElement) + "</g>");
    ASSERT_THAT(document.has_value(), IsTrue());
    SVGForeignObjectElement element =
        document->querySelector("#fo")->cast<SVGForeignObjectElement>();
    ASSERT_THAT(element.setRenderTarget(Frame(200, 40)), IsTrue());

    Renderer renderer;
    CompositorController compositor(*document, renderer);
    compositor.renderFrame(kViewport);
    const auto layers =
        compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
    ASSERT_THAT(layers.size(), Eq(1u));
    EXPECT_THAT(layers[0].entity, Eq(EntityOf(*document, "group")));

    ASSERT_THAT(element.setRenderTarget(Frame(40, 200)), IsTrue());
    compositor.renderFrame(kViewport);
    const RendererBitmap composited = renderer.takeSnapshot();
    RendererDriver reference(renderer);
    reference.draw(*document);
    CompareBitmapToBitmap(composited, renderer.takeSnapshot(),
                          "foreign_object_compositor_group_ancestor", PixelmatchIdentityParams());
  }
  {
    std::optional<SVGDocument> document = Parse(
        "<defs><pattern id='p' patternUnits='userSpaceOnUse' width='8' height='8'>" +
        std::string(kElement) +
        "</pattern></defs><rect id='painted' x='18' y='2' width='12' height='12' fill='url(#p)'/>");
    ASSERT_THAT(document.has_value(), IsTrue());
    SVGForeignObjectElement element =
        document->querySelector("#fo")->cast<SVGForeignObjectElement>();
    ASSERT_THAT(element.setRenderTarget(Frame(200, 40)), IsTrue());

    Renderer renderer;
    CompositorController compositor(*document, renderer);
    compositor.renderFrame(kViewport);
    EXPECT_THAT(compositor.layerCount(), Eq(0u));
  }
}

TEST(ForeignObjectCompositorTests, MarkerContent) {
  ExpectNewFrameComposited(
      "<marker id='mk' markerUnits='userSpaceOnUse' markerWidth='8' "
      "markerHeight='8' overflow='visible'>" +
          std::string(kElement) + "</marker>" + std::string(kDivider) +
          "<path id='marked' d='M20 4 L28 4' stroke='black' "
          "marker-start='url(#mk)'/>",
      {"divider"}, "foreign_object_compositor_marker");
}

TEST(ForeignObjectCompositorTests, FeImageReference) {
  ExpectNewFrameComposited("<defs>" + std::string(kReferencedElement) +
                               "<filter id='f' filterUnits='userSpaceOnUse' x='0' y='0' "
                               "width='32' height='16'><feImage href='#fo'/></filter></defs>" +
                               std::string(kDivider) +
                               "<rect id='filtered' x='18' y='2' width='12' height='12' "
                               "filter='url(#f)'/>",
                           {"divider"}, "foreign_object_compositor_feimage");
}

TEST(ForeignObjectCompositorTests, PatternOfADefsElementDrawnThroughUse) {
  ExpectNewFrameComposited(
      "<defs><pattern id='p' patternUnits='userSpaceOnUse' width='8' "
      "height='8'>" +
          std::string(kElement) +
          "</pattern><rect id='r' width='8' height='8' fill='url(#p)'/>"
          "</defs>" +
          std::string(kDivider) + "<use id='copy' href='#r' x='20' y='2'/>",
      {"divider"}, "foreign_object_compositor_defs_pattern");
}

TEST(ForeignObjectCompositorTests, MarkerOfADefsElementDrawnThroughUse) {
  ExpectNewFrameComposited(
      "<defs><marker id='mk' markerUnits='userSpaceOnUse' markerWidth='8' "
      "markerHeight='8' overflow='visible'>" +
          std::string(kElement) +
          "</marker><path id='marked' d='M0 2 L8 2' stroke='black' "
          "marker-start='url(#mk)'/></defs>" +
          std::string(kDivider) + "<use id='copy' href='#marked' x='20'/>",
      {"divider"}, "foreign_object_compositor_defs_marker");
}

TEST(ForeignObjectCompositorTests, BindingRedrawsOnlyWhatDrawsTheFrame) {
  // The element is only in <defs>; its <use> copy sits in the segment after the promoted divider.
  // A new frame must redraw that segment alone: not the segments before and after it, which a
  // mark left on the undrawn element in <defs> would reach, and not the promoted layers.
  std::optional<SVGDocument> document =
      Parse("<rect x='1' y='10' width='4' height='4' fill='yellow'/><defs>" +
            std::string(kElement) + "</defs>" + std::string(kDivider) +
            "<use id='copy' href='#fo' x='20'/><rect id='other' x='26' y='10' width='4' height='4' "
            "fill='white'/><rect x='1' y='1' width='2' height='2' fill='black'/>");
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = document->querySelector("#fo")->cast<SVGForeignObjectElement>();
  ASSERT_THAT(element.setRenderTarget(Frame(200, 40)), IsTrue());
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

  ASSERT_THAT(element.setRenderTarget(Frame(40, 200)), IsTrue());
  compositor.renderFrame(kViewport);
  const RendererBitmap composited = renderer.takeSnapshot();
  const auto segmentsAfter = compositor.snapshotSegmentInspectorRows();
  const auto layersAfter =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);

  EXPECT_THAT(segmentsAfter[0].generation, Eq(segmentsBefore[0].generation))
      << "the segment before the divider does not draw the frame";
  EXPECT_THAT(segmentsAfter[1].generation, testing::Ne(segmentsBefore[1].generation))
      << "the segment with the <use> copy draws the frame";
  EXPECT_THAT(segmentsAfter[2].generation, Eq(segmentsBefore[2].generation))
      << "the segment after the last layer does not draw the frame";
  ASSERT_THAT(layersAfter.size(), Eq(layersBefore.size()));
  for (std::size_t i = 0; i < layersAfter.size(); ++i) {
    EXPECT_THAT(layersAfter[i].rasterizeCount, Eq(layersBefore[i].rasterizeCount))
        << "layer " << i << " does not draw the frame";
  }
  RendererDriver reference(renderer);
  reference.draw(*document);
  CompareBitmapToBitmap(composited, renderer.takeSnapshot(), "foreign_object_compositor_targeted",
                        PixelmatchIdentityParams());
}

/**
 * Composites \p body, applies \p edit, runs a hit test before the next frame, composites again
 * and compares with a full render.
 *
 * @param body Document content.
 * @param edit Change made between the frames.
 * @param expectStillPending Whether the document must still report the change as pending after
 *   the hit test.
 * @param label Comparison label.
 */
void ExpectEditSurvivesHitTest(std::string_view body, const std::function<void(SVGDocument&)>& edit,
                               bool expectStillPending, std::string_view label) {
  std::optional<SVGDocument> document = Parse(body);
  ASSERT_THAT(document.has_value(), IsTrue());
  ASSERT_THAT(document->querySelector("#fo")->cast<SVGForeignObjectElement>().setRenderTarget(
                  Frame(200, 40)),
              IsTrue());
  Renderer renderer;
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  compositor.promoteEntity(EntityOf(*document, "divider"));
  compositor.renderFrame(kViewport);

  edit(*document);
  DonnerController hitTester(*document);
  std::ignore = hitTester.findIntersecting(Vector2d(3, 3));
  if (expectStillPending) {
    EXPECT_THAT(document->hasPendingRenderInvalidation(), IsTrue())
        << "a hit test must not consume the change before the next frame draws it";
  }

  compositor.renderFrame(kViewport);
  const RendererBitmap composited = renderer.takeSnapshot();
  RendererDriver reference(renderer);
  reference.draw(*document);
  CompareBitmapToBitmap(composited, renderer.takeSnapshot(), label, PixelmatchIdentityParams());
}

constexpr std::string_view kHitTestBody =
    "<foreignObject id='fo' x='2' y='2' width='4' height='3'/>"
    "<rect id='divider' x='12' y='10' width='4' height='4'/>"
    "<rect id='shape' x='8' y='2' width='3' height='3' fill='green'/>";

// An ordinary edit reaches the next composited frame even when a hit test prepares the document
// first, although the document no longer reports it as pending after that hit test.
TEST(ForeignObjectCompositorTests, FillEditSurvivesHitTestBeforeFrame) {
  ExpectEditSurvivesHitTest(
      kHitTestBody,
      [](SVGDocument& document) { document.querySelector("#shape")->setStyle("fill: orange"); },
      /*expectStillPending=*/false, "compositor_fill_edit_hit_test");
}

TEST(ForeignObjectCompositorTests, BindingSurvivesHitTestBeforeFrame) {
  ExpectEditSurvivesHitTest(
      kHitTestBody,
      [](SVGDocument& document) {
        ASSERT_THAT(document.querySelector("#fo")->cast<SVGForeignObjectElement>().setRenderTarget(
                        Frame(40, 200)),
                    IsTrue());
      },
      /*expectStillPending=*/true, "compositor_binding_hit_test");
}

#ifdef DONNER_GEODE_BACKEND_AVAILABLE
/// A host texture frame of one color, on \p device.
geode::HostTextureFrame HostFrame(geode::GeodeDevice& device, test::Texel color,
                                  std::function<void()> onRetired = {}) {
  return geode::WrapHostTexture(
      device, test::MakeHostTexture(device, Vector2i(4, 3), [color](int, int) { return color; }),
      Vector2i(4, 3), std::move(onRetired));
}

/// The document every Geode host texture case composites: the frame, a promoted divider and a
/// `<use>` copy of the frame, so a rebind re-rasterizes segments through offscreen renderers.
std::optional<SVGDocument> HostTextureDocument() {
  return Parse(std::string(kElement) + std::string(kDivider) +
               "<use id='copy' href='#fo' x='20'/>");
}

TEST(ForeignObjectCompositorTests, HostTextureFrameStaysGpuResident) {
  // A host texture frame reaches the composited output through the same dirty path as a CPU frame,
  // sampled by the segment's re-raster on the device: no readback and no upload in the frame, from
  // the main renderer or any offscreen instance on the device.
  std::shared_ptr<geode::GeodeDevice> device(geode::GeodeDevice::CreateHeadless());
  std::optional<SVGDocument> document = HostTextureDocument();
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = document->querySelector("#fo")->cast<SVGForeignObjectElement>();
  ASSERT_THAT(element.setRenderTarget(HostFrame(*device, {200, 40, 40, 255}).frame), IsTrue());

  RendererGeode renderer(device);
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  compositor.promoteEntity(EntityOf(*document, "divider"));
  compositor.renderFrame(kViewport);
  ASSERT_THAT(compositor.layerCount(), Ge(1u));

  test::DeviceTextureUploadCounter uploads(*device);
  RendererDriver reference(renderer);
  for (const test::Texel color : {test::Texel{40, 200, 40, 255}, test::Texel{40, 40, 200, 255}}) {
    // The device's readback count covers every renderer on it, offscreen instances included.
    (void)device->consumeReadbackStats();
    (void)uploads.consumeTextureWriteBytes();
    const geode::HostTextureFrame frame = HostFrame(*device, color);
    (void)uploads.consumeTextureWriteBytes();  // The host's own write of the new texture.
    ASSERT_THAT(element.setRenderTarget(frame.frame), IsTrue());
    compositor.renderFrame(kViewport);
    EXPECT_THAT(device->consumeReadbackStats().count, Eq(0));
    EXPECT_THAT(uploads.consumeTextureWriteBytes(), Eq(0u));
    // The captures below are the test's own explicit readbacks.
    const RendererBitmap composited = renderer.takeSnapshot();
    reference.draw(*document);
    CompareBitmapToBitmap(composited, renderer.takeSnapshot(),
                          "foreign_object_compositor_host_texture", PixelmatchIdentityParams());
  }
  EXPECT_THAT(
      document->registry().ctx().get<components::RenderTargetCounters>().skippedTextureDraws,
      Eq(0u));
}

/// Queue-idle waits on \p device across \p frames composites of the host texture document, each
/// after \p bind binds a new frame to `#fo`. The host retires leases between composites, and
/// \p compositing is true exactly while a composite runs.
template <typename Bind>
std::uint64_t QueueWaitsAcrossComposites(geode::GeodeDevice& device, SVGDocument& document,
                                         RendererGeode& renderer, int frames, bool& compositing,
                                         Bind bind) {
  SVGForeignObjectElement element = document.querySelector("#fo")->cast<SVGForeignObjectElement>();
  // The pixel-identity check creates and tears down an offscreen renderer on the device inside
  // every composite.
  CompositorController compositor(document, renderer,
                                  compositor::CompositorConfig{.verifyPixelIdentity = true});
  const auto composite = [&] {
    compositing = true;
    compositor.renderFrame(kViewport);
    compositing = false;
  };
  bind(element, 0);
  composite();
  compositor.promoteEntity(EntityOf(document, "divider"));
  composite();
  EXPECT_THAT(compositor.layerCount(), Ge(1u));
  std::uint64_t waits = 0;
  for (int i = 1; i <= frames; ++i) {
    bind(element, i);
    const std::uint64_t before = device.queueIdleWaitCountForTesting();
    composite();
    waits += device.queueIdleWaitCountForTesting() - before;
    EXPECT_THAT(compositor.lastRenderFrameStats().pixelIdentityVerification,
                Eq(compositor::PixelIdentityVerificationStatus::Compared));
    device.processHostTextureRetirements();
  }
  return waits;
}

TEST(ForeignObjectCompositorTests, HostTextureFramePerCompositeNeitherWaitsNorCallsBack) {
  // A host binding a new texture frame before every composite: the composites, which tear down an
  // offscreen renderer on the device, add no queue-idle waits over the same composites with CPU
  // frames, and run no lease callbacks; every lease retires once, outside document access.
  constexpr int kFrames = 4;
  std::shared_ptr<geode::GeodeDevice> device(geode::GeodeDevice::CreateHeadless());

  std::uint64_t cpuWaits = 0;
  {
    std::optional<SVGDocument> document = HostTextureDocument();
    ASSERT_THAT(document.has_value(), IsTrue());
    RendererGeode renderer(device);
    bool compositing = false;
    cpuWaits = QueueWaitsAcrossComposites(
        *device, *document, renderer, kFrames, compositing,
        [](SVGForeignObjectElement& element, int i) {
          EXPECT_THAT(element.setRenderTarget(Frame(static_cast<std::uint8_t>(40 * i), 200)),
                      IsTrue());
        });
  }

  std::optional<SVGDocument> document = HostTextureDocument();
  ASSERT_THAT(document.has_value(), IsTrue());
  std::vector<std::shared_ptr<geode::HostTextureLease>> leases;
  std::vector<int> calls(kFrames + 1, 0);
  bool calledUnderAccess = false;
  bool calledDuringComposite = false;
  bool compositing = false;
  std::uint64_t hostWaits = 0;
  {
    RendererGeode renderer(device);
    hostWaits = QueueWaitsAcrossComposites(
        *device, *document, renderer, kFrames, compositing,
        [&](SVGForeignObjectElement& element, int i) {
          geode::HostTextureFrame frame =
              HostFrame(*device, {static_cast<std::uint8_t>(40 * i), 40, 200, 255}, [&, i] {
                ++calls[i];
                calledUnderAccess |= document->handle()->currentThreadHasAccess();
                calledDuringComposite |= compositing;
              });
          leases.push_back(frame.lease);
          EXPECT_THAT(element.setRenderTarget(std::move(frame.frame)), IsTrue());
        });
  }
  EXPECT_THAT(hostWaits, Eq(cpuWaits)) << "host frames add no queue-idle waits to a composite";

  document->querySelector("#fo")->cast<SVGForeignObjectElement>().clearRenderTarget();
  (void)device->waitForQueueIdle();
  device->processHostTextureRetirements();
  ASSERT_THAT(leases.size(), Eq(static_cast<std::size_t>(kFrames + 1)));
  for (int i = 0; i <= kFrames; ++i) {
    SCOPED_TRACE(i);
    EXPECT_THAT(leases[i]->retired(), IsTrue());
    EXPECT_THAT(calls[i], Eq(1));
  }
  EXPECT_THAT(calledUnderAccess, IsFalse());
  EXPECT_THAT(calledDuringComposite, IsFalse()) << "no callback runs inside a composite";
}

TEST(ForeignObjectCompositorTests, HostTextureBoundFrameUsesFastPathAndStaysGpuResident) {
  std::shared_ptr<geode::GeodeDevice> device(geode::GeodeDevice::CreateHeadless());
  std::optional<SVGDocument> document =
      Parse("<rect x='1' y='10' width='4' height='4' fill='yellow'/>" + std::string(kElement) +
            std::string(kDivider) + "<rect x='26' y='10' width='4' height='4' fill='white'/>");
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element = document->querySelector("#fo")->cast<SVGForeignObjectElement>();
  ASSERT_THAT(element.setRenderTarget(HostFrame(*device, {200, 40, 40, 255}).frame), IsTrue());
  const Entity foEntity = EntityOf(*document, "fo");
  const Entity dividerEntity = EntityOf(*document, "divider");

  RendererGeode renderer(device);
  CompositorController compositor(*document, renderer);
  compositor.renderFrame(kViewport);
  compositor.promoteEntity(dividerEntity);
  compositor.renderFrame(kViewport);
  compositor.renderFrame(kViewport);

  const auto layersBefore =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
  const auto segmentsBefore = compositor.snapshotSegmentInspectorRows();
  ASSERT_THAT(layersBefore.size(), Eq(2u));
  const auto findLayerRow = [](const auto& rows, Entity entity) {
    return std::find_if(rows.begin(), rows.end(),
                        [entity](const auto& row) { return row.entity == entity; });
  };
  const auto foBeforeIt = findLayerRow(layersBefore, foEntity);
  const auto dividerBeforeIt = findLayerRow(layersBefore, dividerEntity);
  ASSERT_THAT(foBeforeIt, testing::Ne(layersBefore.end()));
  ASSERT_THAT(dividerBeforeIt, testing::Ne(layersBefore.end()));
  const auto countersBefore = compositor.fastPathCountersForTesting();

  test::DeviceTextureUploadCounter uploads(*device);
  (void)device->consumeReadbackStats();
  (void)uploads.consumeTextureWriteBytes();
  const geode::HostTextureFrame nextFrame = HostFrame(*device, {40, 200, 40, 255});
  (void)uploads.consumeTextureWriteBytes();
  ASSERT_THAT(element.setRenderTarget(nextFrame.frame), IsTrue());
  compositor.renderFrame(kViewport);

  EXPECT_THAT(device->consumeReadbackStats().count, Eq(0));
  EXPECT_THAT(uploads.consumeTextureWriteBytes(), Eq(0u));
  const auto countersAfter = compositor.fastPathCountersForTesting();
  EXPECT_THAT(countersAfter.fastPathFrames, Eq(countersBefore.fastPathFrames + 1u));
  EXPECT_THAT(countersAfter.slowPathFramesWithDirty, Eq(countersBefore.slowPathFramesWithDirty));

  const auto layersAfter =
      compositor.snapshotLayerInspectorRows(CompositorController::SnapshotThumbnails::Omit);
  const auto segmentsAfter = compositor.snapshotSegmentInspectorRows();
  const auto foAfterIt = findLayerRow(layersAfter, foEntity);
  const auto dividerAfterIt = findLayerRow(layersAfter, dividerEntity);
  ASSERT_THAT(foAfterIt, testing::Ne(layersAfter.end()));
  ASSERT_THAT(dividerAfterIt, testing::Ne(layersAfter.end()));
  EXPECT_THAT(foAfterIt->rasterizeCount, Eq(foBeforeIt->rasterizeCount + 1u));
  EXPECT_THAT(dividerAfterIt->rasterizeCount, Eq(dividerBeforeIt->rasterizeCount));
  ASSERT_THAT(segmentsAfter.size(), Eq(segmentsBefore.size()));
  for (std::size_t i = 0; i < segmentsAfter.size(); ++i) {
    EXPECT_THAT(segmentsAfter[i].generation, Eq(segmentsBefore[i].generation));
  }

  const RendererBitmap composited = renderer.takeSnapshot();
  RendererDriver reference(renderer);
  reference.draw(*document);
  CompareBitmapToBitmap(composited, renderer.takeSnapshot(),
                        "foreign_object_compositor_host_texture_fast_path",
                        PixelmatchIdentityParams());
  EXPECT_THAT(
      document->registry().ctx().get<components::RenderTargetCounters>().skippedTextureDraws,
      Eq(0u));
}
#endif

}  // namespace
}  // namespace donner::svg
