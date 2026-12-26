#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Utils.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/tests/RunfileGate.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/compositor/CompositorControllerInternal.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"

namespace donner::svg::compositor {
namespace {

// Geode's flat and texture-composited paths can differ at antialiased SVG contour edges. Use the
// shared renderer-suite perceptual threshold there, while requiring zero non-AA mismatches;
// tile-vs-tile damage and demotion comparisons below remain strict identity.
constexpr auto kGeodeFlatReferenceParams =
    editor::tests::ApprovedPixelToleranceParams(0.02f, 0, /*includeAntiAliasing=*/false);

void ExpectOffArtboardPixels(const RendererBitmap& fullTile, int rows, const char* label) {
  ASSERT_FALSE(fullTile.empty());
  ASSERT_GT(rows, 0);
  ASSERT_LE(rows, fullTile.dimensions.y);
  RendererBitmap crop;
  crop.dimensions = Vector2i(fullTile.dimensions.x, rows);
  crop.rowBytes = static_cast<std::size_t>(crop.dimensions.x) * 4u;
  crop.alphaType = fullTile.alphaType;
  crop.pixels.resize(crop.rowBytes * static_cast<std::size_t>(rows));
  for (int y = 0; y < rows; ++y) {
    std::copy_n(fullTile.pixels.data() + static_cast<std::size_t>(y) * fullTile.rowBytes,
                crop.rowBytes, crop.pixels.data() + static_cast<std::size_t>(y) * crop.rowBytes);
  }
  RendererBitmap transparent = crop;
  std::fill(transparent.pixels.begin(), transparent.pixels.end(), 0u);
  int changedPixels = -1;
  editor::tests::CompareBitmapToBitmap(crop, transparent, label,
                                       editor::tests::BitmapGoldenCompareParams{
                                           .threshold = 0.0f,
                                           .maxMismatchedPixels = std::numeric_limits<int>::max(),
                                           .includeAntiAliasing = true,
                                       },
                                       &changedPixels);
  if (changedPixels <= 100) {
    // The failing path emits the shared helper's actual/expected/diff/side-by-side artifacts.
    editor::tests::CompareBitmapToBitmap(crop, transparent, label,
                                         editor::tests::PixelmatchIdentityParams());
  }
  EXPECT_GT(changedPixels, 100) << label << " must retain source pixels above the artboard";
}

TEST(CompositorGeodeSplashTest, ConcurrentAnimationRetainsUnchangedTextInstances) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  constexpr std::string_view kText =
      "<text x='8' y='30' font-size='20'>Retained animation text</text>";
  const std::string prefix = "<svg xmlns='http://www.w3.org/2000/svg' width='256' height='64'>";
  const std::string source = prefix + std::string(kText) +
                             "<rect x='8' y='40' width='16' height='16' fill='red'>"
                             "<animate attributeName='x' from='8' to='24' dur='1s' "
                             "repeatCount='indefinite'/></rect></svg>";
  const std::string reference =
      prefix + std::string(kText) + "<rect x='16' y='40' width='16' height='16' fill='red'/></svg>";
  ParseWarningSink warnings;
  auto expectedParsed = parser::SVGParser::ParseSVG(reference, warnings);
  ASSERT_FALSE(expectedParsed.hasError());
  SVGDocument expectedDocument = std::move(expectedParsed.result());
  RenderViewport viewport;
  viewport.size = Vector2d(256, 64);
  viewport.devicePixelRatio = 1.0;
  RendererGeode referenceRenderer;
  RendererDriver(referenceRenderer).draw(expectedDocument, viewport, Transform2d());
  ASSERT_GT(referenceRenderer.lastFrameTimings().counters.glyphResidencyUploads, 0u);
  const RendererBitmap expected = referenceRenderer.takeSnapshot();
  ASSERT_FALSE(expected.empty());

  uint64_t singleThreadedWrites = 0;
  uint64_t singleThreadedBytes = 0;
  for (const ThreadingMode mode : {ThreadingMode::SingleThreaded, ThreadingMode::ConcurrentDom}) {
    SCOPED_TRACE(static_cast<int>(mode));
    auto parsed = parser::SVGParser::ParseSVG(source, warnings);
    ASSERT_FALSE(parsed.hasError());
    SVGDocument document = std::move(parsed.result());
    document.setThreadingMode(mode);
    RendererGeode renderer;
    CompositorConfig config;
    config.autoPromoteAnimations = false;
    config.complexityBucketing = false;
    config.mandatoryHintScope = MandatoryHintScope::FilterOnly;
    config.deferFirstFrameWarmup = true;
    {
      DocumentWriteAccess access = document.writeAccess();
      CompositorController compositor(document, renderer, config);
      for (double time : {0.0, 0.25, 0.5}) {
        document.setTime(time);
        compositor.renderFrame(viewport);
      }
    }
    const auto counters = renderer.lastFrameTimings().counters;
    EXPECT_GT(counters.glyphResidencyHits, 0u);
    EXPECT_EQ(counters.glyphResidencyUploads, 0u);
    if (mode == ThreadingMode::SingleThreaded) {
      singleThreadedWrites = counters.bufferWrites;
      singleThreadedBytes = counters.bufferWriteBytes;
    } else {
      EXPECT_EQ(counters.bufferWrites, singleThreadedWrites);
      EXPECT_EQ(counters.bufferWriteBytes, singleThreadedBytes);
    }
    const RendererBitmap actual = renderer.takeSnapshot();
    ASSERT_FALSE(actual.empty());
    editor::tests::CompareBitmapToBitmap(actual, expected, "concurrent_animation_text",
                                         editor::tests::PixelmatchIdentityParams());
  }
  EXPECT_FALSE(warnings.hasWarnings());
}

TEST(CompositorGeodeSplashTest, ConcurrentAnimationPreservesRepeatedAndOffscreenText) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  constexpr std::string_view kScene = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="128" height="96">
    <defs><text id="word" font-size="16">Twin</text></defs>
    <use href="#word" x="4" y="20" fill="red"/>
    <use href="#word" x="64" y="20" fill="blue"/>
    <g opacity="0.5">
      <use href="#word" x="4" y="44" fill="green"/>
      <use href="#word" x="64" y="44" fill="purple"/>
    </g>
  )svg";
  constexpr std::string_view kExpandedScene = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="128" height="96">
    <text font-size="16" x="4" y="20" fill="red">Twin</text>
    <text font-size="16" x="64" y="20" fill="blue">Twin</text>
    <g opacity="0.5">
      <text font-size="16" x="4" y="44" fill="green">Twin</text>
      <text font-size="16" x="64" y="44" fill="purple">Twin</text>
    </g>
  )svg";
  const std::string source =
      std::string(kScene) +
      "<rect x='8' y='64' width='16' height='16' fill='red'>"
      "<animate attributeName='x' from='8' to='24' dur='1s' repeatCount='indefinite'/>"
      "</rect></svg>";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  RendererGeode renderer;
  RenderViewport viewport;
  viewport.size = Vector2d(128, 96);
  viewport.devicePixelRatio = 1.0;
  CompositorConfig config;
  config.autoPromoteAnimations = false;
  config.complexityBucketing = false;
  config.mandatoryHintScope = MandatoryHintScope::FilterOnly;
  config.deferFirstFrameWarmup = true;
  CompositorController compositor(document, renderer, config);
  for (const double time : {0.25, 0.5, 0.75, 0.25}) {
    SCOPED_TRACE(time);
    {
      DocumentWriteAccess access = document.writeAccess();
      document.setTime(time);
      compositor.renderFrame(viewport);
    }
    EXPECT_GT(renderer.lastFrameTimings().counters.glyphResidencyHits, 0u);
    const RendererBitmap actual = renderer.takeSnapshot();
    ASSERT_FALSE(actual.empty());
    const std::string reference = std::string(kExpandedScene) + "<rect x='" +
                                  std::to_string(static_cast<int>(8 + time * 16)) +
                                  "' y='64' width='16' height='16' fill='red'/></svg>";
    auto expectedParsed = parser::SVGParser::ParseSVG(reference, warnings);
    ASSERT_FALSE(expectedParsed.hasError());
    SVGDocument expectedDocument = std::move(expectedParsed.result());
    RendererGeode referenceRenderer;
    RendererDriver(referenceRenderer).draw(expectedDocument, viewport, Transform2d());
    const RendererBitmap expected = referenceRenderer.takeSnapshot();
    ASSERT_FALSE(expected.empty());
    editor::tests::CompareBitmapToBitmap(actual, expected, "concurrent_repeated_offscreen_text",
                                         editor::tests::PixelmatchIdentityParams());
  }
  EXPECT_FALSE(warnings.hasWarnings());
}

TEST(CompositorGeodeSplashTest, OffArtboardShineRetainsSourcePixelsInSelectedTile) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(892, 512);
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);

  const auto shine = document.querySelector("#Background_shine");
  ASSERT_TRUE(shine.has_value());
  const auto ellipse = document.querySelector("#Background_shine ellipse");
  ASSERT_TRUE(ellipse.has_value());
  const Entity shineEntity = shine->unsafeEntityHandle().entity();
  Renderer renderer;
  RenderViewport viewport;
  viewport.size = Vector2d(892, 512);
  viewport.devicePixelRatio = 1.0;
  RendererDriver boundsDriver(renderer);
  const auto [firstEntity, lastEntity] =
      std::pair{shineEntity, ellipse->unsafeEntityHandle().entity()};
  const auto clipped = boundsDriver.computeEntityRangeBounds(document.registry(), firstEntity,
                                                             lastEntity, viewport, Transform2d());
  const auto full = boundsDriver.computeEntityRangeBounds(
      document.registry(), firstEntity, lastEntity, viewport, Transform2d(),
      RendererDriver::EntityRangeBoundsOptions{.clipToCanvas = false});
  ASSERT_TRUE(clipped.has_value());
  ASSERT_TRUE(full.has_value());
  EXPECT_GE(clipped->topLeft.y, 0.0);
  EXPECT_LT(full->topLeft.y, -200.0);

  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.promoteEntity(shineEntity, InteractionHint::Selection));
  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());
  const auto selectedTiles = compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::All);
  const auto selectedTile = std::find_if(
      selectedTiles.begin(), selectedTiles.end(),
      [shineEntity](const CompositorTile& tile) { return tile.layerEntity == shineEntity; });
  ASSERT_NE(selectedTile, selectedTiles.end());
  ASSERT_NE(selectedTile->textureSnapshot, nullptr);
  EXPECT_LT(selectedTile->canvasOffsetPx.y, -200.0);
  const RendererBitmap tileBitmap = selectedTile->textureSnapshot->takeSnapshot();
  ASSERT_FALSE(tileBitmap.empty());
  const int formerlyOffArtboardRows =
      std::min(tileBitmap.dimensions.y, static_cast<int>(-selectedTile->canvasOffsetPx.y));
  ExpectOffArtboardPixels(tileBitmap, formerlyOffArtboardRows, "shine_parent_off_artboard");

  ASSERT_TRUE(compositor.promoteEntity(shineEntity, InteractionHint::ActiveDrag));
  shine->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(0, 300)));
  compositor.renderFrame(viewport);
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.lastRenderFrameStats().cachedTileCount, 0)
      << "The first downward drag must move the complete selected bitmap without rerendering";
  const auto draggedTiles = compositor.snapshotTilesForUpload();
  EXPECT_THAT(draggedTiles, ::testing::Contains(::testing::Truly([shineEntity](const auto& tile) {
                return tile.layerEntity == shineEntity && tile.isDragTarget &&
                       tile.canvasFromBitmap.translation().y >= 300.0;
              })));

  auto referenceParsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(referenceParsed.hasError());
  SVGDocument referenceDocument = std::move(referenceParsed.result());
  referenceDocument.setCanvasSize(892, 512);
  const auto referenceShine = referenceDocument.querySelector("#Background_shine");
  ASSERT_TRUE(referenceShine.has_value());
  referenceShine->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(0, 300)));
  Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(referenceDocument, viewport, Transform2d());
  const RendererBitmap actual = renderer.takeSnapshot();
  const RendererBitmap expected = referenceRenderer.takeSnapshot();
  editor::tests::CompareBitmapToBitmap(actual, expected, "shine_full_object_drag",
                                       kGeodeFlatReferenceParams);
}

TEST(CompositorGeodeSplashTest, OffArtboardShineEllipseChildAlsoKeepsFullSelectedTile) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(892, 512);
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(892, 512);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);

  const auto ellipse = document.querySelector("#Background_shine ellipse");
  ASSERT_TRUE(ellipse.has_value());
  const Entity entity = ellipse->unsafeEntityHandle().entity();
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::Selection));
  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());
  const auto tiles = compositor.snapshotTilesForUpload();
  const auto selectedTile = std::find_if(tiles.begin(), tiles.end(), [entity](const auto& tile) {
    return tile.layerEntity == entity;
  });
  ASSERT_NE(selectedTile, tiles.end());
  ASSERT_NE(selectedTile->textureSnapshot, nullptr);
  EXPECT_LT(selectedTile->canvasOffsetPx.y, -200.0);
  const RendererBitmap childBitmap = selectedTile->textureSnapshot->takeSnapshot();
  ASSERT_FALSE(childBitmap.empty());
  const int negativeRows =
      std::min(childBitmap.dimensions.y, static_cast<int>(-selectedTile->canvasOffsetPx.y));
  ExpectOffArtboardPixels(childBitmap, negativeRows, "shine_ellipse_off_artboard");

  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));
  ellipse->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(0, 300)));
  compositor.renderFrame(viewport);
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.lastRenderFrameStats().cachedTileCount, 0);
  EXPECT_THAT(compositor.snapshotTilesForUpload(),
              ::testing::Contains(::testing::Truly([entity](const auto& tile) {
                return tile.layerEntity == entity && tile.isDragTarget &&
                       tile.canvasFromBitmap.translation().y >= 300.0;
              })));
}

TEST(CompositorGeodeSplashTest, UnsupportedOffArtboardMarkerUsesOwningTiles) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"
                  viewBox="0 0 100 100">
        <defs><marker id="arrow" markerWidth="8" markerHeight="8" refX="4" refY="4">
          <path d="M0 0 L8 4 L0 8 Z" fill="black"/>
        </marker></defs>
        <path id="outside" d="M12 -24 L42 24" fill="none" stroke="black"
              marker-end="url(#arrow)"/>
      </svg>)svg",
      warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(100, 100);
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  const RenderViewport viewport{Vector2d(100, 100)};
  compositor.renderFrame(viewport);
  const auto previousTiles = compositor.snapshotTilesForUpload();
  ASSERT_FALSE(previousTiles.empty());
  const auto outside = document.querySelector("#outside");
  ASSERT_TRUE(outside.has_value());
  EXPECT_EQ(
      compositor.promoteEntity(outside->unsafeEntityHandle().entity(), InteractionHint::Selection),
      CompositorController::PromoteResult::OwningTilesRequired)
      << "Unknown marker extent must not be presented as a viewport-clipped selected tile";
  EXPECT_FALSE(compositor.isPromoted(outside->unsafeEntityHandle().entity()));
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation())
      << "The prior complete owning-tile frame remains available after refusal";
}

TEST(CompositorGeodeSplashTest, SelectedParentOwnsMaskedDescendantsWithoutDoublePaint) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(1536, 1024);
  auto referenceParsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(referenceParsed.hasError());
  SVGDocument referenceDocument = std::move(referenceParsed.result());
  referenceDocument.setCanvasSize(1536, 1024);
  Renderer referenceRenderer;

  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(1536, 1024);
  viewport.devicePixelRatio = 1.0;
  const auto expectReferencePixels = [&](const char* phase) {
    const RendererBitmap actual = renderer.takeSnapshot();
    RendererDriver(referenceRenderer).draw(referenceDocument, viewport, Transform2d());
    const RendererBitmap expected = referenceRenderer.takeSnapshot();
    editor::tests::CompareBitmapToBitmap(actual, expected, phase, kGeodeFlatReferenceParams);
  };
  compositor.renderFrame(viewport);
  expectReferencePixels("cold baseline");
  const auto parent = document.querySelector("#geode");
  const auto maskedChild = document.querySelector("#shell-facets");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(maskedChild.has_value());
  const Entity parentEntity = parent->unsafeEntityHandle().entity();
  const Entity childEntity = maskedChild->unsafeEntityHandle().entity();
  ASSERT_NE(compositor.findLayerForTest(childEntity), nullptr);

  ASSERT_TRUE(compositor.promoteEntity(parentEntity, InteractionHint::Selection));
  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());
  expectReferencePixels("selected parent");
  EXPECT_EQ(compositor.findLayerForTest(childEntity), nullptr);
  EXPECT_NE(compositor.findLayerForTest(parentEntity), nullptr);
  auto tiles = compositor.snapshotTilesForUpload();
  EXPECT_THAT(tiles, ::testing::Contains(::testing::Truly([parentEntity](const auto& tile) {
                return tile.layerEntity == parentEntity && tile.isDragTarget &&
                       tile.textureSnapshot != nullptr;
              })));
  EXPECT_THAT(tiles,
              ::testing::Not(::testing::Contains(::testing::Truly(
                  [childEntity](const auto& tile) { return tile.layerEntity == childEntity; }))));

  ASSERT_TRUE(compositor.promoteEntity(parentEntity, InteractionHint::ActiveDrag));
  parent->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(12, 4)));
  const auto referenceParent = referenceDocument.querySelector("#geode");
  ASSERT_TRUE(referenceParent.has_value());
  referenceParent->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(12, 4)));
  compositor.renderFrame(viewport);
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  expectReferencePixels("first parent drag");
  EXPECT_EQ(compositor.lastRenderFrameStats().cachedTileCount, 0)
      << "The masked descendants should travel in the retained parent tile on first motion";
  tiles = compositor.snapshotTilesForUpload();
  EXPECT_THAT(tiles, ::testing::Contains(::testing::Truly([parentEntity](const auto& tile) {
                return tile.layerEntity == parentEntity && tile.isDragTarget &&
                       tile.canvasFromBitmap.translation().x > 0.0;
              })));

  compositor.renderFrame(viewport);
  expectReferencePixels("steady parent drag");

  compositor.demoteEntity(parentEntity);
  compositor.renderFrame(viewport);
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.findLayerForTest(parentEntity), nullptr);
  EXPECT_NE(compositor.findLayerForTest(childEntity), nullptr)
      << "The mandatory mask layer must resume immediately after parent deselection";

  // The editor presents the compositor's texture tile set. Compare that exact user-facing
  // payload and ordering with a fresh compositor at the same document transform. The backend's
  // separate flattened main target is not used by the editor's Geode presentation path.
  CompositorController fresh(referenceDocument, referenceRenderer, config);
  fresh.renderFrame(viewport);
  const auto actualTiles = compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::All);
  const auto expectedTiles = fresh.snapshotTilesForUpload(CompositorTileBitmapPayload::All);
  ASSERT_EQ(actualTiles.size(), expectedTiles.size());
  for (std::size_t i = 0; i < actualTiles.size(); ++i) {
    const CompositorTile& actual = actualTiles[i];
    const CompositorTile& expected = expectedTiles[i];
    EXPECT_EQ(actual.layerEntity, expected.layerEntity) << i;
    EXPECT_EQ(actual.bitmapDims, expected.bitmapDims) << i;
    EXPECT_EQ(actual.canvasOffsetPx, expected.canvasOffsetPx) << i;
    EXPECT_EQ(actual.canvasFromBitmap, expected.canvasFromBitmap) << i;
    EXPECT_EQ(actual.immediate, expected.immediate) << i;
    const RendererBitmap actualBitmap =
        actual.textureSnapshot != nullptr ? actual.textureSnapshot->takeSnapshot() : actual.bitmap;
    const RendererBitmap expectedBitmap = expected.textureSnapshot != nullptr
                                              ? expected.textureSnapshot->takeSnapshot()
                                              : expected.bitmap;
    if (!actualBitmap.empty() && !expectedBitmap.empty()) {
      editor::tests::CompareBitmapToBitmap(actualBitmap, expectedBitmap,
                                           "restored_geode_tile_" + std::to_string(i),
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

TEST(CompositorGeodeSplashTest, FailedExclusiveParentAllocationRestoresMandatoryChildren) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(1536, 1024);
  RendererGeode renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(1536, 1024);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());
  const auto previousCompleteTiles = compositor.snapshotTilesForUpload();
  ASSERT_GT(previousCompleteTiles.size(), 4u);

  const auto parent = document.querySelector("#geode");
  const auto child = document.querySelector("#shell-facets");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());
  const Entity parentEntity = parent->unsafeEntityHandle().entity();
  const Entity childEntity = child->unsafeEntityHandle().entity();
  ASSERT_TRUE(compositor.promoteEntity(parentEntity, InteractionHint::Selection));
  renderer.setSurfaceBudgetForTesting(/*maximumSurfaces=*/256,
                                      /*maximumBytes=*/1u * 1024u * 1024u);
  compositor.renderFrame(viewport);

  EXPECT_GT(compositor.lastRenderFrameStats().textureAllocationFailureCount, 0);
  EXPECT_FALSE(compositor.hasCompleteTileSetForPresentation())
      << "An incomplete exclusive frame must not replace the last complete editor presentation";
  EXPECT_FALSE(compositor.isPromoted(parentEntity));
  EXPECT_NE(compositor.findLayerForTest(childEntity), nullptr)
      << "Allocation refusal must restore the mandatory descendant assignment";
  EXPECT_EQ(compositor.promoteEntity(parentEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::MemoryLimit)
      << "The same-size retry must not immediately reconstruct the failed exclusive tile";
  EXPECT_FALSE(previousCompleteTiles.empty());
}

/// Bytes of one RGBA surface the size of the 200x200 budget-test canvas.
constexpr std::uint64_t kBudgetCanvasBytes = 200u * 200u * 4u;

/// A 200x200 document with a white background and two half-transparent groups, each of which owns
/// a mandatory layer covering the canvas.
constexpr std::string_view kTwoCanvasLayersSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <rect width="200" height="200" fill="white"/>
      <g id="a" opacity="0.5"><rect width="200" height="200" fill="red"/></g>
      <g id="b" opacity="0.5"><rect width="200" height="200" fill="blue"/></g>
    </svg>)svg";

/// Parses @p source into @p document at a 200x200 canvas; call through `ASSERT_NO_FATAL_FAILURE`.
void ParseBudgetDocument(std::string_view source, SVGDocument& document) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  ASSERT_FALSE(parsed.hasError());
  document = std::move(parsed.result());
  document.setCanvasSize(200, 200);
}

/// Compositor settings of the budget tests: tiles for every slot, warmed on the first frame.
CompositorConfig BudgetTestConfig() {
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  config.complexityBucketing = false;
  config.dynamicImmediateStaticSpans = false;
  return config;
}

/// Whether any layer or static span of @p compositor is presented directly after budget strikes.
bool AnySlotPresentedDirectly(const CompositorController& compositor, SVGDocument& document,
                              std::initializer_list<const char*> layerIds) {
  for (const char* id : layerIds) {
    const auto element = document.querySelector(id);
    const CompositorLayer* layer =
        element ? compositor.findLayerForTest(element->unsafeEntityHandle().entity()) : nullptr;
    if (layer != nullptr && layer->immediatePlan().budgetImmediate) {
      return true;
    }
  }
  return std::ranges::any_of(
      compositor.snapshotStaticSpanPlansForTesting(),
      [](const CompositorController::StaticSpanPlan& plan) { return plan.budgetImmediate; });
}

// A tile the per-frame surface budget refused only because another tile of the same frame took
// it would fit on its own. Zooming re-rasterizes both layers in each zoomed frame, so the second
// is refused in two frames running; it must be retried rather than presented directly, and the
// tile set completes once each tile has had a frame to itself. The budget holds one and a half
// canvas-sized surfaces.
TEST(CompositorGeodeBudgetTest, TileRefusedBehindAnotherTileIsRetriedNotPresentedDirectly) {
  SVGDocument document;
  ASSERT_NO_FATAL_FAILURE(ParseBudgetDocument(kTwoCanvasLayersSvg, document));
  RendererGeode renderer;
  renderer.setSurfaceBudgetForTesting(/*maximumSurfaces=*/256, kBudgetCanvasBytes * 3 / 2);
  CompositorController compositor(document, renderer, BudgetTestConfig());
  const RenderViewport viewport{Vector2d(200, 200)};

  compositor.renderFrame(viewport, Transform2d::Scale(1.0));
  compositor.renderFrame(viewport, Transform2d::Scale(1.1));
  ASSERT_THAT(compositor.lastRenderFrameStats().textureAllocationFailureCount, ::testing::Gt(0))
      << "the zoomed frame must refuse a tile for this case to mean anything";
  bool complete = false;
  for (int frame = 0; frame < 8 && !complete; ++frame) {
    compositor.renderFrame(viewport, Transform2d::Scale(1.2));
    complete = compositor.hasCompleteTileSetForPresentation();
    EXPECT_FALSE(AnySlotPresentedDirectly(compositor, document, {"#a", "#b"}))
        << "frame " << frame << ": every tile fits the budget on its own";
  }
  EXPECT_TRUE(complete) << "each tile fits on its own, so the tile set must complete";
}

// The span half of the rule: two canvas-sized static spans separated by a mandatory layer that lies
// off the canvas and so allocates nothing. Editing the background each frame keeps the first span
// dirty, so it takes the budget before the second span in every frame and the second is refused
// behind it, frame after frame. The first span's tile is the only tile those frames allocate and
// the second span fits on its own, so it must stay a tile to retry rather than be presented
// directly, and once the edits stop the tile set completes.
TEST(CompositorGeodeBudgetTest, SpanRefusedBehindAnotherSpanIsRetriedNotPresentedDirectly) {
  constexpr std::string_view kTwoSpansSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
        <rect id="background" width="200" height="200" fill="white"/>
        <g opacity="0.5"><rect x="400" y="90" width="20" height="20" fill="red"/></g>
        <rect x="10" y="10" width="180" height="180" fill="blue" fill-opacity="0.5"/>
      </svg>)svg";
  SVGDocument document;
  ASSERT_NO_FATAL_FAILURE(ParseBudgetDocument(kTwoSpansSvg, document));
  auto background = document.querySelector("#background");
  ASSERT_THAT(background, ::testing::Optional(::testing::_));
  RendererGeode renderer;
  renderer.setSurfaceBudgetForTesting(/*maximumSurfaces=*/256, kBudgetCanvasBytes * 3 / 2);
  CompositorConfig config = BudgetTestConfig();
  config.immediateStaticSpans = false;
  config.tightBoundedSegments = false;
  CompositorController compositor(document, renderer, config);
  const RenderViewport viewport{Vector2d(200, 200)};
  const auto noSpanPresentedDirectly = [&] {
    return std::ranges::none_of(
        compositor.snapshotStaticSpanPlansForTesting(),
        [](const CompositorController::StaticSpanPlan& plan) { return plan.budgetImmediate; });
  };

  int refusedFrames = 0;
  for (int frame = 0; frame < 4; ++frame) {
    background->setAttribute("fill", frame % 2 == 0 ? "#fefefe" : "white");
    compositor.renderFrame(viewport);
    refusedFrames += compositor.lastRenderFrameStats().textureAllocationFailureCount > 0 ? 1 : 0;
    EXPECT_TRUE(noSpanPresentedDirectly()) << "edited frame " << frame;
  }
  ASSERT_THAT(refusedFrames, ::testing::Ge(2))
      << "the second span must be refused behind the first in several frames for this case to "
         "mean anything";
  bool complete = false;
  for (int frame = 0; frame < 6 && !complete; ++frame) {
    compositor.renderFrame(viewport);
    complete = compositor.hasCompleteTileSetForPresentation();
    EXPECT_TRUE(noSpanPresentedDirectly()) << "quiet frame " << frame;
  }
  EXPECT_TRUE(complete) << "each span fits on its own, so the tile set must complete";
}

// A span whose tile cannot fit the budget even alone is struck although another tile allocated
// before it in the same frame. Editing a small span ahead of it keeps that span dirty, so it takes
// the first allocation of every frame; the canvas-sized span after it needs more than the whole
// budget of three quarters of a surface. It must be struck in the first two frames that refuse it
// and then drawn directly, with no further refusals, rather than drawn and refused in every frame.
TEST(CompositorGeodeBudgetTest, SpanTooLargeForTheBudgetIsStruckBehindAnEditedSpan) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
        <rect id="small" width="20" height="20" fill="white"/>
        <g opacity="0.5"><rect x="400" y="90" width="20" height="20" fill="red"/></g>
        <rect width="200" height="200" fill="blue"/>
      </svg>)svg";
  SVGDocument document;
  ASSERT_NO_FATAL_FAILURE(ParseBudgetDocument(kSource, document));
  auto small = document.querySelector("#small");
  ASSERT_THAT(small, ::testing::Optional(::testing::_));
  RendererGeode renderer;
  renderer.setSurfaceBudgetForTesting(/*maximumSurfaces=*/256, kBudgetCanvasBytes * 3 / 4);
  CompositorConfig config = BudgetTestConfig();
  config.immediateStaticSpans = false;
  CompositorController compositor(document, renderer, config);
  const RenderViewport viewport{Vector2d(200, 200)};
  const auto canvasSpanDrawnDirectly = [&] {
    return std::ranges::any_of(
        compositor.snapshotStaticSpanPlansForTesting(),
        [](const CompositorController::StaticSpanPlan& plan) { return plan.budgetImmediate; });
  };

  for (int frame = 0; frame < 10; ++frame) {
    SCOPED_TRACE(frame);
    small->setAttribute("fill", frame % 2 == 0 ? "#fefefe" : "white");
    compositor.renderFrame(viewport);
    if (frame >= 2) {
      EXPECT_TRUE(canvasSpanDrawnDirectly()) << "struck in the first two frames that refused it";
    }
    if (frame >= 3) {
      EXPECT_THAT(compositor.lastRenderFrameStats().textureAllocationFailureCount, ::testing::Eq(0))
          << "a span drawn directly is not drawn into a tile again";
    }
  }
}

class MaskProofRenderer : public RendererGeode {
public:
  void pushMask(const std::optional<Box2d>& bounds, MaskType type,
                ColorInterpolation interpolation) override {
    ++maskPasses;
    RendererGeode::pushMask(bounds, type, interpolation);
  }

  int maskPasses = 0;
};

TEST(CompositorGeodeSplashTest, DamagePatchUsesLocalPatternBoundsThenRestoresOwnerBounds) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="160">
        <defs><pattern id="tile" patternUnits="userSpaceOnUse" width="8" height="8">
          <rect width="4" height="8" fill="blue"/>
        </pattern></defs>
        <g id="owner"><rect x="104" y="104" width="32" height="32" fill="url(#tile)"/></g>
        <rect id="outside" x="8" y="8" width="16" height="16" fill="red"/>
      </svg>)svg",
      warnings);
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(160, 160);
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  const auto owner = document.querySelector("#owner");
  const auto outside = document.querySelector("#outside");
  ASSERT_THAT(owner, testing::Optional(testing::_));
  ASSERT_THAT(outside, testing::Optional(testing::_));
  Registry& registry = document.registry();
  const Entity first = owner->unsafeEntityHandle().entity();
  const Entity last = registry.get<components::RenderingInstanceComponent>(first).subtreeLastEntity;
  const RenderViewport viewport{Vector2d(160, 160)};
  RendererGeode renderer;
  RendererDriver driver(renderer);
  driver.drawEntityRange(registry, first, last, viewport, Transform2d());
  const RendererBitmap expected = renderer.takeSnapshot();

  // Both the tile content and the following sibling are near the origin. The former must
  // render in its own coordinate system and the latter must be culled in owner coordinates.
  const Box2d damage(Vector2d(100, 100), Vector2d(140, 140));
  driver.setConservativeEarlyLeafCulling(true);
  renderer.beginFrame(viewport);
  const bool finished = driver.drawEntityRangeIntoCurrentFrameInterruptibly(
      registry, first, outside->unsafeEntityHandle().entity(), viewport, Transform2d(), damage, {});
  renderer.endFrame();
  ASSERT_THAT(finished, testing::IsTrue());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected, "damage_pattern",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(CompositorGeodeSplashTest, DamageMaskProofMatchesFullMaskAndRejectsUnsafeCases) {
  struct Case {
    const char* label;
    const char* attributes;
    const char* useAttributes;
    double left;
    bool elides;
    bool animateOpacity = false;
  };
  for (const Case& test : {
           Case{"white", "", "fill='white'", 24, true},
           Case{"opaque alpha", "mask-type='alpha'", "fill='navy'", 24, true},
           Case{"translated use", "", "fill='white' transform='translate(3 4)'", 24, true},
           Case{"edge", "", "fill='white'", 8, false},
           Case{"region edge", "x='30'", "fill='white'", 24, false},
           Case{"nonwhite luminance", "", "fill='navy'", 24, false},
           Case{"transparent", "", "fill='white' fill-opacity='.5'", 24, false},
           Case{"stroke", "", "fill='white' stroke='black'", 24, false},
           Case{"filter", "", "fill='white' filter='url(#f)'", 24, false},
           Case{"animated opacity", "", "fill='white'", 24, false, true},
           Case{"rotated use", "", "fill='white' transform='rotate(6)'", 24, false},
       }) {
    SCOPED_TRACE(test.label);
    const std::string source =
        "<svg xmlns='http://www.w3.org/2000/svg' width='128' height='128'><defs>"
        "<path id='contour' d='M8 8 L120 8 L120 120 L8 120 Z'/>"
        "<filter id='f'><feGaussianBlur stdDeviation='2'/></filter>"
        "<mask id='m' maskUnits='userSpaceOnUse' y='0' width='128' height='128' " +
        std::string(test.attributes) + "><use href='#contour' " + test.useAttributes + ">" +
        (test.animateOpacity ? "<animate attributeName='fill-opacity' from='1' to='.5' dur='1s'/>"
                             : "") +
        "</use></mask></defs><g id='owner' mask='url(#m)'>"
        "<rect width='60' height='60' fill='#b09cfe'/>"
        "<path d='M14 20 L50 30 L16 42 Z' fill='#ffd043' fill-opacity='.6'/>"
        "</g></svg>";
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(source, warnings);
    ASSERT_FALSE(parsed.hasError());
    SVGDocument document = std::move(parsed.result());
    document.setCanvasSize(128, 128);
    if (test.animateOpacity) {
      document.setTime(0.5);
    }
    RendererUtils::prepareDocumentForRendering(document, false, warnings);
    const auto owner = document.querySelector("#owner");
    ASSERT_THAT(owner, testing::Optional(testing::_));
    const Entity first = owner->unsafeEntityHandle().entity();
    Registry& registry = document.registry();
    const auto& ownerInstance = registry.get<components::RenderingInstanceComponent>(first);
    const Entity last = ownerInstance.subtreeLastEntity;
    RenderViewport viewport;
    viewport.size = Vector2d(24, 24);
    const Transform2d patchFromCanvas = Transform2d::Translate(-test.left, -20);
    MaskProofRenderer normalRenderer;
    MaskProofRenderer provingRenderer;
    RendererDriver normal(normalRenderer);
    RendererDriver proving(provingRenderer);
    proving.setDamageMaskElisionEnabled(true);
    ASSERT_TRUE(
        normal.drawEntityRangeInterruptibly(registry, first, last, viewport, patchFromCanvas, {}));
    ASSERT_TRUE(
        proving.drawEntityRangeInterruptibly(registry, first, last, viewport, patchFromCanvas, {}));
    EXPECT_GT(normalRenderer.maskPasses, 0);
    EXPECT_EQ(provingRenderer.maskPasses, test.elides ? 0 : normalRenderer.maskPasses);
    editor::tests::CompareBitmapToBitmap(provingRenderer.takeSnapshot(),
                                         normalRenderer.takeSnapshot(), test.label,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

void ExpectMaskedDragRepaintsOwner(const char* selector) {
  SCOPED_TRACE(selector);
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(1536, 1024);
  auto referenceParsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_THAT(referenceParsed.hasError(), testing::IsFalse());
  SVGDocument referenceDocument = std::move(referenceParsed.result());
  referenceDocument.setCanvasSize(1536, 1024);

  std::unique_ptr<geode::GeodeDevice> createdDevice = geode::GeodeDevice::CreateHeadless();
  ASSERT_THAT(createdDevice, testing::NotNull());
  std::shared_ptr<geode::GeodeDevice> device(std::move(createdDevice));
  RendererGeode renderer(device);
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(1536, 1024);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);
  const auto owner = document.querySelector("#cavity-artwork");
  const auto target = document.querySelector(selector);
  const auto referenceTarget = referenceDocument.querySelector(selector);
  ASSERT_THAT(owner, testing::Optional(testing::_));
  ASSERT_THAT(target, testing::Optional(testing::_));
  ASSERT_THAT(referenceTarget, testing::Optional(testing::_));
  const Entity ownerEntity = owner->unsafeEntityHandle().entity();
  const CompositorLayer* ownerLayer = compositor.findLayerForTest(ownerEntity);
  ASSERT_THAT(ownerLayer, testing::NotNull());
  ASSERT_THAT(ownerLayer->textureSnapshot(), testing::NotNull());
  const Vector2i ownerDims = ownerLayer->textureSnapshot()->dimensions();
  EXPECT_LT(static_cast<std::int64_t>(ownerDims.x) * ownerDims.y,
            static_cast<std::int64_t>(viewport.size.x * viewport.size.y) / 4)
      << "The masked cavity must use conservative source bounds";
  const std::uint64_t ownerGeneration = ownerLayer->generation();
  // These faces sit inside clipped crystals, so a held drag cannot rebuild the cavity from
  // pieces (see `MaskedChildDragSkipsPiecesWhenSplitWouldChangeCompositing`) and patches only
  // its damage in the owner.
  EXPECT_EQ(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag),
      CompositorController::PromoteResult::OwningTilesRequired)
      << selector << " stays inside the shared cavity mask";

  // Several held moves, each patched from the previous one, must track a full re-raster of the
  // final position without rebuilding the document's render tree.
  for (const double x : {4.0, 8.0, 12.0}) {
    target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(x, 0)));
    const CompositorController::FastPathCounters before = compositor.fastPathCountersForTesting();
    const std::uint64_t submittedBefore = device->runtimeDevice().lastSubmittedSerial();
    compositor.renderFrame(viewport);
    const CompositorController::FastPathCounters& after = compositor.fastPathCountersForTesting();
    EXPECT_EQ(after.fastPathFrames, before.fastPathFrames + 1)
        << selector << " held move to x=" << x << " must not rebuild the render tree";
    EXPECT_EQ(after.slowPathFramesWithDirty, before.slowPathFramesWithDirty) << selector;
    EXPECT_EQ(compositor.lastRenderFrameStats().damagePatchTileCount, 1) << selector;
    EXPECT_THAT(device->runtimeDevice().lastSubmittedSerial() - submittedBefore, testing::Eq(2u))
        << selector << " damage patch and final composition must each submit once";
  }
  referenceTarget->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(12, 0)));
  ASSERT_THAT(compositor.hasCompleteTileSetForPresentation(), testing::IsTrue()) << selector;
  ownerLayer = compositor.findLayerForTest(ownerEntity);
  ASSERT_THAT(ownerLayer, testing::NotNull());
  std::cerr << "[GEODE-CAVITY] " << selector << " tile=" << ownerDims.x << "x" << ownerDims.y
            << " owner_raster_ms=" << ownerLayer->lastRasterizeMs()
            << " cached_frame_ms=" << compositor.lastRenderFrameStats().cachedRasterizeMs << "\n";
  EXPECT_GT(ownerLayer->generation(), ownerGeneration)
      << selector << " must update its owning masked tile while the pointer is held";
  EXPECT_EQ(compositor.lastRenderFrameStats().damagePatchTileCount, 1) << selector;
  EXPECT_LT(compositor.lastRenderFrameStats().damagePatchGeometryDraws, 400u)
      << selector << " must cull unrelated cavity facets from the damage render";
  Renderer freshOwnerRenderer;
  CompositorController freshOwner(referenceDocument, freshOwnerRenderer, config);
  freshOwner.renderFrame(viewport);
  const auto referenceOwner = referenceDocument.querySelector("#cavity-artwork");
  ASSERT_THAT(referenceOwner, testing::Optional(testing::_));
  const CompositorLayer* freshOwnerLayer =
      freshOwner.findLayerForTest(referenceOwner->unsafeEntityHandle().entity());
  ASSERT_THAT(freshOwnerLayer, testing::NotNull());
  ASSERT_THAT(ownerLayer->textureSnapshot(), testing::NotNull());
  ASSERT_THAT(freshOwnerLayer->textureSnapshot(), testing::NotNull());
  EXPECT_THAT(ownerLayer->canvasOffset(), testing::Eq(freshOwnerLayer->canvasOffset()));
  editor::tests::CompareBitmapToBitmap(ownerLayer->textureSnapshot()->takeSnapshot(),
                                       freshOwnerLayer->textureSnapshot()->takeSnapshot(),
                                       std::string(selector) + "_damage_patch_vs_full_owner",
                                       editor::tests::PixelmatchIdentityParams());
  // EditorShellTest.GeodeMaskedChildrenUpdateCanvasThroughTwoHeldMoves proves visible first and
  // second held-frame motion. Here the exact owner texture must match a full re-raster even
  // though the incremental path draws only the changed rectangle.
}

TEST(CompositorGeodeSplashTest, MaskedCrystalFaceDragRepaintsOwningTileBeforeRelease) {
  ExpectMaskedDragRepaintsOwner("#central-crown-face-2");
}

TEST(CompositorGeodeSplashTest, MaskedAdjacentFaceDragRepaintsOwningTileBeforeRelease) {
  ExpectMaskedDragRepaintsOwner("#central-crown-face-3");
}

TEST(CompositorGeodeSplashTest, MaskedSilhouetteDragRepaintsOwningTileBeforeRelease) {
  ExpectMaskedDragRepaintsOwner("#central-silhouette");
}

// Renders `source` with `selector` translated by `translation` in a fresh compositor, through
// `surfaceFromCanvas`, and returns the owner layer's texture, the reference for a held-drag owner
// texture.
RendererBitmap FreshOwnerTexture(std::string_view source, const char* ownerSelector,
                                 const char* selector, const Vector2d& translation,
                                 const RenderViewport& viewport, Vector2d* canvasOffset,
                                 const Transform2d& surfaceFromCanvas = Transform2d()) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(static_cast<int>(viewport.size.x), static_cast<int>(viewport.size.y));
  const auto target = document.querySelector(selector);
  EXPECT_TRUE(target.has_value());
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(translation));
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  compositor.renderFrame(viewport, surfaceFromCanvas);
  const auto owner = document.querySelector(ownerSelector);
  EXPECT_TRUE(owner.has_value());
  const CompositorLayer* layer = compositor.findLayerForTest(owner->unsafeEntityHandle().entity());
  EXPECT_NE(layer, nullptr);
  if (layer == nullptr || layer->textureSnapshot() == nullptr) {
    return RendererBitmap{};
  }
  *canvasOffset = layer->canvasOffset();
  return layer->textureSnapshot()->takeSnapshot();
}

TEST(CompositorGeodeSplashTest, CancelledDamagePatchRetainsOwnerAndRecoversExactly) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(1536, 1024);

  // Readback counters belong to the device. A pooled device can still include
  // snapshots taken by earlier tests, so start this observation on its own device.
  auto created = geode::GeodeDevice::CreateHeadless();
  ASSERT_THAT(created, testing::NotNull());
  std::shared_ptr<geode::GeodeDevice> device(std::move(created));
  RendererGeode renderer(device);
  CancellationToken cancellation;
  bool cancellationArmed = false;
  std::uint64_t observedDamageDraws = 0;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  bool cancelOnYield = false;
  config.yieldBetweenTiles = [&] {
    if (cancelOnYield && observedDamageDraws > 0) {
      cancellation.cancel();
    }
  };
  config.damageCancellationHookForTesting = [&](std::uint64_t geometryDraws) {
    observedDamageDraws = std::max(observedDamageDraws, geometryDraws);
    if (cancellationArmed && geometryDraws > 0) {
      cancellation.cancel();
    }
  };
  CompositorController compositor(document, renderer, config);
  const RenderViewport viewport{Vector2d(1536, 1024)};
  ASSERT_THAT(compositor.renderFrame(viewport, cancellation), testing::IsTrue());

  const auto owner = document.querySelector("#cavity-artwork");
  const auto target = document.querySelector("#central-crown-face-3");
  ASSERT_THAT(owner, testing::Optional(testing::_));
  ASSERT_THAT(target, testing::Optional(testing::_));
  const Entity ownerEntity = owner->unsafeEntityHandle().entity();
  const CompositorLayer* ownerLayer = compositor.findLayerForTest(ownerEntity);
  ASSERT_THAT(ownerLayer, testing::NotNull());
  ASSERT_THAT(ownerLayer->textureSnapshot(), testing::NotNull());
  const std::uint64_t generationBefore = ownerLayer->generation();
  const std::shared_ptr<const RendererTextureSnapshot> payloadBefore =
      ownerLayer->textureSnapshot();
  ASSERT_THAT(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag),
      testing::Eq(CompositorController::PromoteResult::OwningTilesRequired));

  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(4, 0)));
  cancellationArmed = true;
  EXPECT_THAT(compositor.renderFrame(viewport, cancellation), testing::IsFalse());
  EXPECT_THAT(observedDamageDraws, testing::Gt(0u));
  ownerLayer = compositor.findLayerForTest(ownerEntity);
  ASSERT_THAT(ownerLayer, testing::NotNull());
  EXPECT_THAT(ownerLayer->generation(), testing::Eq(generationBefore));
  EXPECT_THAT(ownerLayer->textureSnapshot(), testing::Eq(payloadBefore));
  EXPECT_THAT(compositor.lastRenderFrameStats().cachedTileCount, testing::Eq(0));
  EXPECT_THAT(compositor.lastRenderFrameStats().immediateTileCount, testing::Eq(0));
  EXPECT_THAT(compositor.lastRenderFrameStats().damagePatchTileCount, testing::Eq(0));
  EXPECT_THAT(compositor.lastRenderFrameStats().damagePatchGeometryDraws, testing::Eq(0u));
  EXPECT_THAT(compositor.lastRenderFrameStats().textureAllocationFailureCount, testing::Eq(0));

  cancellation.reset();
  cancellationArmed = false;
  observedDamageDraws = 0;
  ASSERT_THAT(compositor.renderFrame(viewport, cancellation), testing::IsTrue());
  ASSERT_THAT(compositor.hasCompleteTileSetForPresentation(), testing::IsTrue());
  ownerLayer = compositor.findLayerForTest(ownerEntity);
  ASSERT_THAT(ownerLayer, testing::NotNull());
  ASSERT_THAT(ownerLayer->textureSnapshot(), testing::NotNull());
  EXPECT_THAT(ownerLayer->generation(), testing::Gt(generationBefore));
  EXPECT_THAT(renderer.consumeReadbackStats().count, testing::Eq(0));

  Vector2d referenceOffset;
  const RendererBitmap reference =
      FreshOwnerTexture(source.contents, "#cavity-artwork", "#central-crown-face-3", Vector2d(4, 0),
                        viewport, &referenceOffset);
  EXPECT_THAT(ownerLayer->canvasOffset(), testing::Eq(referenceOffset));
  editor::tests::CompareBitmapToBitmap(ownerLayer->textureSnapshot()->takeSnapshot(), reference,
                                       "cancelled_damage_patch_recovery",
                                       editor::tests::PixelmatchIdentityParams());
  // Cancellation delivered by the post-install yield still leaves a completed tile.
  const auto recovered = ownerLayer->textureSnapshot();
  const auto recoveredGeneration = ownerLayer->generation();
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(8, 0)));
  observedDamageDraws = 0;
  cancelOnYield = true;
  ASSERT_THAT(compositor.renderFrame(viewport, cancellation), testing::IsFalse());
  ownerLayer = compositor.findLayerForTest(ownerEntity);
  ASSERT_THAT(ownerLayer, testing::NotNull());
  EXPECT_THAT(ownerLayer->generation(), testing::Gt(recoveredGeneration));
  ASSERT_THAT(ownerLayer->textureSnapshot(), testing::NotNull());
  EXPECT_THAT(ownerLayer->textureSnapshot(), testing::Ne(recovered));
  EXPECT_THAT(compositor.lastRenderFrameStats().damagePatchTileCount, testing::Eq(1));
  EXPECT_THAT(compositor.lastRenderFrameStats().cachedTileCount, testing::Eq(1));
  EXPECT_THAT(compositor.lastRenderFrameStats().immediateTileCount, testing::Eq(0));
}

struct HeldMaskedDragResult {
  std::uint64_t fastPathFrames = 0;
  std::uint64_t slowPathFrames = 0;
  int maskedChildComposeTiles = 0;
  int damagePatchTiles = 0;
  RendererBitmap ownerTexture;
  Vector2d ownerCanvasOffset;
};

// Drags `selector` inside the masked `ownerSelector` group through `steps` held frames, each
// translating it by `stepTranslation` and rendered through `surfaceFromCanvas`, and reports the
// fast-path counters for those frames.
HeldMaskedDragResult RunHeldMaskedDrag(std::string_view source, const char* ownerSelector,
                                       const char* selector, const Vector2d& stepTranslation,
                                       int steps, const RenderViewport& viewport,
                                       const Transform2d& surfaceFromCanvas = Transform2d()) {
  HeldMaskedDragResult result;
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(static_cast<int>(viewport.size.x), static_cast<int>(viewport.size.y));
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  compositor.renderFrame(viewport, surfaceFromCanvas);
  const auto owner = document.querySelector(ownerSelector);
  const auto target = document.querySelector(selector);
  EXPECT_TRUE(owner.has_value());
  EXPECT_TRUE(target.has_value());
  if (!owner.has_value() || !target.has_value()) {
    return result;
  }
  const Entity ownerEntity = owner->unsafeEntityHandle().entity();
  EXPECT_EQ(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag),
      CompositorController::PromoteResult::OwningTilesRequired)
      << selector << " stays inside its masked owner";
  const CompositorController::FastPathCounters before = compositor.fastPathCountersForTesting();
  for (int step = 1; step <= steps; ++step) {
    const CompositorLayer* ownerLayer = compositor.findLayerForTest(ownerEntity);
    EXPECT_NE(ownerLayer, nullptr);
    const std::uint64_t generationBefore = ownerLayer != nullptr ? ownerLayer->generation() : 0;
    target->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(stepTranslation * static_cast<double>(step)));
    compositor.renderFrame(viewport, surfaceFromCanvas);
    EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation()) << selector << " step " << step;
    ownerLayer = compositor.findLayerForTest(ownerEntity);
    EXPECT_NE(ownerLayer, nullptr);
    if (ownerLayer != nullptr) {
      EXPECT_GT(ownerLayer->generation(), generationBefore)
          << selector << " must update its owning masked tile on held step " << step;
    }
    result.maskedChildComposeTiles += compositor.lastRenderFrameStats().maskedChildComposeTileCount;
    result.damagePatchTiles += compositor.lastRenderFrameStats().damagePatchTileCount;
  }
  const CompositorController::FastPathCounters after = compositor.fastPathCountersForTesting();
  result.fastPathFrames = after.fastPathFrames - before.fastPathFrames;
  result.slowPathFrames = after.slowPathFramesWithDirty - before.slowPathFramesWithDirty;
  if (const CompositorLayer* ownerLayer = compositor.findLayerForTest(ownerEntity);
      ownerLayer != nullptr && ownerLayer->textureSnapshot() != nullptr) {
    result.ownerTexture = ownerLayer->textureSnapshot()->takeSnapshot();
    result.ownerCanvasOffset = ownerLayer->canvasOffset();
  }
  return result;
}

// Separately drawn pieces are stored at 8 bits per channel before they are composited, so a
// recomposed owner may differ from one full draw by rounding in partially covered pixels.
constexpr auto kRecomposedOwnerParams =
    editor::tests::ApprovedPixelToleranceParams(0.02f, 0, /*includeAntiAliasing=*/false);

TEST(CompositorGeodeSplashTest, MaskedChildHeldDragTakesFastPath) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  RenderViewport viewport;
  viewport.size = Vector2d(1536, 1024);
  viewport.devicePixelRatio = 1.0;
  constexpr int kSteps = 3;
  const Vector2d step(12, 0);
  for (const auto& [ownerSelector, selector] :
       {std::pair{"#cavity-artwork", "#cavity-facet-001"},
        std::pair{"#cavity-artwork", "#central-crystal"},
        std::pair{"#colored-mineral-faces", "#agate-light-1"},
        std::pair{"#shell-facets", "#shell-facet-001"}}) {
    SCOPED_TRACE(selector);
    const HeldMaskedDragResult held =
        RunHeldMaskedDrag(source.contents, ownerSelector, selector, step, kSteps, viewport);
    EXPECT_EQ(held.fastPathFrames, static_cast<std::uint64_t>(kSteps));
    EXPECT_EQ(held.slowPathFrames, 0u);
    EXPECT_EQ(held.maskedChildComposeTiles, kSteps);
    Vector2d referenceOffset;
    const RendererBitmap reference =
        FreshOwnerTexture(source.contents, ownerSelector, selector,
                          step * static_cast<double>(kSteps), viewport, &referenceOffset);
    ASSERT_FALSE(held.ownerTexture.empty());
    ASSERT_FALSE(reference.empty());
    EXPECT_EQ(held.ownerCanvasOffset, referenceOffset);
    editor::tests::CompareBitmapToBitmap(held.ownerTexture, reference,
                                         std::string(selector) + "_recomposed_vs_full_owner",
                                         kRecomposedOwnerParams);
  }
}

constexpr std::string_view kSoftMaskOverlapSource = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
    <defs>
      <linearGradient id="fade" x1="0" x2="1">
        <stop offset="0" stop-color="white"/>
        <stop offset="1" stop-color="black"/>
      </linearGradient>
      <mask id="m" maskUnits="userSpaceOnUse" maskContentUnits="userSpaceOnUse"
            x="0" y="0" width="96" height="96">
        <rect width="96" height="96" fill="url(#fade)"/>
      </mask>
    </defs>
    <g id="owner" mask="url(#m)">
      <rect id="below" x="8" y="8" width="60" height="60" fill="#0a0" fill-opacity="0.6"/>
      <g id="plain">
        <rect id="target" x="20" y="20" width="30" height="30" fill="#c00" fill-opacity="0.7"/>
      </g>
      <circle id="above" cx="50" cy="50" r="20" fill="#00c" fill-opacity="0.5"/>
    </g>
  </svg>
)svg";

TEST(CompositorGeodeSplashTest, SoftMaskOverlapHeldDragMatchesFullOwner) {
  const RenderViewport viewport{Vector2d(96, 96)};
  constexpr int kSteps = 2;
  const Vector2d step(5, 3);
  const HeldMaskedDragResult held =
      RunHeldMaskedDrag(kSoftMaskOverlapSource, "#owner", "#target", step, kSteps, viewport);
  EXPECT_EQ(held.fastPathFrames, static_cast<std::uint64_t>(kSteps));
  EXPECT_EQ(held.slowPathFrames, 0u);
  EXPECT_EQ(held.maskedChildComposeTiles, kSteps);
  Vector2d referenceOffset;
  const RendererBitmap reference =
      FreshOwnerTexture(kSoftMaskOverlapSource, "#owner", "#target",
                        step * static_cast<double>(kSteps), viewport, &referenceOffset);
  ASSERT_FALSE(held.ownerTexture.empty());
  ASSERT_FALSE(reference.empty());
  EXPECT_EQ(held.ownerCanvasOffset, referenceOffset);
  editor::tests::CompareBitmapToBitmap(held.ownerTexture, reference,
                                       "soft_mask_overlap_recomposed_vs_full_owner",
                                       kRecomposedOwnerParams);
}

TEST(CompositorGeodeSplashTest, HeldDragMatchesFullOwnerWhenContentUsesOtherContent) {
  constexpr int kSteps = 2;
  // Each case sets the content of the owner's mask and the attributes of a shape beside the target.
  // The owner is drawn from pieces unless its mask uses content outside the mask's own range.
  struct Case {
    std::string_view name;
    std::string_view maskContent;
    std::string_view sibling;
    int composeTiles;
  };
  constexpr Case kCases[] = {
      {"plain", "<path d='M0 0H64V64H0Z' fill='white'/>", "fill='blue'", kSteps},
      {"mask_in_mask", "<path d='M0 0H64V64H0Z' fill='white' mask='url(#half)'/>", "fill='blue'",
       0},
      {"pattern_in_mask", "<path d='M0 0H64V64H0Z' fill='url(#tile)'/>", "fill='blue'", 0},
      {"marker_in_mask", "<path d='M0 0H64V64H0Z' fill='white' marker-start='url(#dot)'/>",
       "fill='blue'", 0},
      {"pattern_before_shape_in_mask",
       "<path d='M0 0H64V64H0Z' fill='url(#tile)'/><path d='M0 0H64V20H0Z' fill='white'/>",
       "fill='blue'", kSteps},
      {"mask_on_group_in_mask", "<g mask='url(#half)'><path d='M0 0H64V64H0Z' fill='white'/></g>",
       "fill='blue'", kSteps},
      {"mask_on_sibling", "<path d='M0 0H64V64H0Z' fill='white'/>", "fill='blue' mask='url(#half)'",
       kSteps},
      {"pattern_on_sibling", "<path d='M0 0H64V64H0Z' fill='white'/>", "fill='url(#tile)'", kSteps},
      {"marker_on_sibling", "<path d='M0 0H64V64H0Z' fill='white'/>",
       "fill='blue' marker-start='url(#dot)'", kSteps},
  };
  const RenderViewport viewport{Vector2d(64, 64)};
  const Vector2d step(5, 3);
  for (const Case& item : kCases) {
    SCOPED_TRACE(item.name);
    const std::string source = std::format(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
          <mask id="half" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
            <rect width="32" height="64" fill="white"/>
          </mask>
          <pattern id="tile" width="8" height="8" patternUnits="userSpaceOnUse">
            <rect width="4" height="8" fill="white"/>
          </pattern>
          <marker id="dot" markerUnits="userSpaceOnUse" markerWidth="8" markerHeight="8">
            <rect width="8" height="8" fill="white"/>
          </marker>
          <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
            {}
          </mask>
          <g id="owner" mask="url(#m)">
            <path d="M8 8H48V48H8Z" {}/>
            <rect id="target" x="12" y="12" width="12" height="12" fill="red"/>
          </g>
        </svg>)svg",
        item.maskContent, item.sibling);
    const HeldMaskedDragResult held =
        RunHeldMaskedDrag(source, "#owner", "#target", step, kSteps, viewport);
    Vector2d referenceOffset;
    const RendererBitmap reference =
        FreshOwnerTexture(source, "#owner", "#target", step * static_cast<double>(kSteps), viewport,
                          &referenceOffset);
    ASSERT_FALSE(held.ownerTexture.empty());
    ASSERT_FALSE(reference.empty());
    EXPECT_EQ(held.maskedChildComposeTiles, item.composeTiles);
    RendererBitmap transparent = reference;
    std::fill(transparent.pixels.begin(), transparent.pixels.end(), 0u);
    int visiblePixels = 0;
    editor::tests::CompareBitmapToBitmap(reference, transparent,
                                         std::string(item.name) + "_visible_owner",
                                         editor::tests::BitmapGoldenCompareParams{
                                             .threshold = 0.0f,
                                             .maxMismatchedPixels = std::numeric_limits<int>::max(),
                                             .includeAntiAliasing = true,
                                         },
                                         &visiblePixels);
    EXPECT_THAT(visiblePixels, testing::Gt(0));
    EXPECT_EQ(held.ownerCanvasOffset, referenceOffset);
    editor::tests::CompareBitmapToBitmap(held.ownerTexture, reference,
                                         std::string(item.name) + "_held_vs_full_owner",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(CompositorGeodeSplashTest, HeldDragKeepsContentCreatedUnderAnEarlierCopy) {
  // The copy is drawn below the target and the original above it, and they share their content. An
  // earlier group can share the owner's mask, whose shape has content of its own.
  const RenderViewport viewport{Vector2d(64, 64)};
  const Vector2d step(3, 2);
  constexpr int kSteps = 2;
  struct Case {
    std::string_view attributes;
    std::string_view maskFill = "white";
    std::string_view earlierGroup = "";
    bool usesPieces = true;
  };
  constexpr Case kCases[] = {
      {.attributes = "fill='blue'"},
      {.attributes = "fill='blue' marker-start='url(#dot)'"},
      {.attributes = "fill='url(#tile)'"},
      {.attributes = "fill='blue' mask='url(#half)'"},
      {.attributes = "fill='blue'",
       .maskFill = "url(#light)",
       .earlierGroup = "<g mask='url(#m)'><rect y='48' width='16' height='16' fill='blue'/></g>",
       .usesPieces = false},
  };
  for (const Case& item : kCases) {
    SCOPED_TRACE(testing::Message() << item.attributes << " mask " << item.maskFill);
    const std::string source =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
          <marker id="dot" markerUnits="userSpaceOnUse" markerWidth="8" markerHeight="8">
            <rect width="8" height="8" fill="lime"/>
          </marker>
          <pattern id="tile" width="8" height="8" patternUnits="userSpaceOnUse">
            <rect width="4" height="8" fill="lime"/>
          </pattern>
          <pattern id="light" width="8" height="8" patternUnits="userSpaceOnUse">
            <rect width="4" height="8" fill="white"/>
          </pattern>
          <mask id="half" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
            <rect width="16" height="64" fill="white"/>
          </mask>
          <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
            <rect width="64" height="64" fill=")svg" +
        std::string(item.maskFill) + R"svg("/>
          </mask>)svg" +
        std::string(item.earlierGroup) + R"svg(
          <g id="owner" mask="url(#m)">
            <use href="#p" x="30"/>
            <rect id="target" x="12" y="40" width="12" height="12" fill="red"/>
            <path id="p" d="M8 8H24V24H8Z" )svg" +
        std::string(item.attributes) + R"svg(/>
          </g>
        </svg>)svg";
    const HeldMaskedDragResult held =
        RunHeldMaskedDrag(source, "#owner", "#target", step, kSteps, viewport);
    Vector2d referenceOffset;
    const RendererBitmap reference =
        FreshOwnerTexture(source, "#owner", "#target", step * static_cast<double>(kSteps), viewport,
                          &referenceOffset);
    ASSERT_FALSE(held.ownerTexture.empty());
    ASSERT_FALSE(reference.empty());
    EXPECT_EQ(held.maskedChildComposeTiles > 0, item.usesPieces);
    editor::tests::CompareBitmapToBitmap(held.ownerTexture, reference, "content_of_earlier_copy",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(CompositorGeodeSplashTest, MaskedChildDragSkipsPiecesWhenSplitWouldChangeCompositing) {
  // An owner with opacity, or a non-plain group between the owner and the dragged shape, cannot
  // be rebuilt from separately drawn pieces: those contexts composite their whole subtree. Each
  // case is paired with whether the owner is instead patched over the shape's old and new coverage
  // without rebuilding the render tree; the rest prepare the document and render the owner.
  struct Case {
    std::string_view source;
    bool patchesWithoutRebuild;
  };
  for (const auto& [source, patchesWithoutRebuild] : std::initializer_list<Case>{
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
                   <rect width="96" height="96" fill="white"/>
                 </mask>
               </defs>
               <g id="owner" mask="url(#m)" opacity="0.5">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <rect id="target" x="20" y="20" width="30" height="30" fill="#c00"/>
               </g>
             </svg>)svg"),
            true},
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
                   <rect width="96" height="96" fill="white"/>
                 </mask>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <g opacity="0.5">
                   <rect id="target" x="20" y="20" width="30" height="30" fill="#c00"/>
                 </g>
               </g>
             </svg>)svg"),
            true},
           // A clip-path on a group between the owner and the target stays put while the target
           // moves, like the geode splash's crystal faces inside their clipped crystals.
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
                   <rect width="96" height="96" fill="white"/>
                 </mask>
                 <clipPath id="c" clipPathUnits="userSpaceOnUse">
                   <rect x="16" y="16" width="40" height="40"/>
                 </clipPath>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <g clip-path="url(#c)">
                   <rect id="target" x="20" y="20" width="30" height="30" fill="#c00"/>
                 </g>
               </g>
             </svg>)svg"),
            true},
           // An owner with a clip-path, a filter or a blend mode composites its whole content.
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white"/>
                 </mask>
                 <clipPath id="c" clipPathUnits="userSpaceOnUse"><rect x="4" y="4" width="80" height="80"/></clipPath>
               </defs>
               <g id="owner" mask="url(#m)" clip-path="url(#c)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <rect id="target" x="20" y="20" width="30" height="30" fill="#c00"/>
               </g>
             </svg>)svg"),
            true},
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white"/>
                 </mask>
                 <filter id="f"><feGaussianBlur stdDeviation="1"/></filter>
               </defs>
               <g id="owner" mask="url(#m)" filter="url(#f)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <rect id="target" x="20" y="20" width="30" height="30" fill="#c00"/>
               </g>
             </svg>)svg"),
            false},
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white"/>
                 </mask>
               </defs>
               <rect width="96" height="96" fill="#ff0"/>
               <g id="owner" mask="url(#m)" style="mix-blend-mode: multiply">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <rect id="target" x="20" y="20" width="30" height="30" fill="#c00"/>
               </g>
             </svg>)svg"),
            false},
           // A filtered group between the owner and the target is a layer of its own.
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white"/>
                 </mask>
                 <filter id="f"><feGaussianBlur stdDeviation="1"/></filter>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <g filter="url(#f)">
                   <rect id="target" x="20" y="20" width="30" height="30" fill="#c00"/>
                 </g>
               </g>
             </svg>)svg"),
            false},
           // Part of the target lies outside the canvas when the pieces would be drawn.
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white"/>
                 </mask>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <rect id="target" x="-20" y="20" width="40" height="30" fill="#c00"/>
               </g>
             </svg>)svg"),
            true},
           // Markers and pattern tiles render content instantiated after their host.
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white"/>
                 </mask>
                 <marker id="dot" markerWidth="6" markerHeight="6" refX="3" refY="3">
                   <circle cx="3" cy="3" r="3" fill="#00c"/>
                 </marker>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <path id="target" d="M20 20 L50 20" stroke="#c00" stroke-width="4"
                       marker-end="url(#dot)"/>
               </g>
             </svg>)svg"),
            false},
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white"/>
                 </mask>
                 <pattern id="p" width="8" height="8" patternUnits="userSpaceOnUse">
                   <rect width="4" height="4" fill="#00c"/>
                 </pattern>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <g id="target">
                   <rect x="20" y="20" width="10" height="10" fill="#c00"/>
                   <rect x="30" y="30" width="20" height="20" fill="url(#p)"/>
                 </g>
               </g>
             </svg>)svg"),
            false},
           // A `use` copy of the target would keep its old position in the other pieces.
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white"/>
                 </mask>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <rect id="target" x="20" y="20" width="20" height="20" fill="#c00"/>
                 <use href="#target" x="30" y="30"/>
               </g>
             </svg>)svg"),
            false},
           // A `use` copy of the target inside the owner's mask would keep the mask in place.
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white" fill-opacity="0.5"/>
                   <use href="#target" fill="white"/>
                 </mask>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <rect id="target" x="20" y="20" width="20" height="20" fill="#c00"/>
               </g>
             </svg>)svg"),
            false},
           // An feImage of the target draws its live instances into another element's filter.
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white"/>
                 </mask>
                 <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
                   <feImage href="#target"/>
                 </filter>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <rect id="target" x="20" y="20" width="20" height="20" fill="#c00"/>
                 <rect x="50" y="50" width="30" height="30" fill="#00c" filter="url(#f)"/>
               </g>
             </svg>)svg"),
            false},
           // Text laid out along the target as a `<textPath>` would keep its old layout in the
           // other pieces.
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white"/>
                 </mask>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <path id="target" d="M 12 36 L 64 36" stroke="#c00" stroke-width="2"/>
                 <text font-size="12" fill="#00c"><textPath href="#target">Follow</textPath></text>
               </g>
             </svg>)svg"),
            false},
           // Text has no tight bounds to check against the owner tile.
           {std::string_view(R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="0" width="136" height="96">
                   <rect x="-20" width="136" height="96" fill="white"/>
                 </mask>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
                 <text id="target" x="20" y="44" font-size="20" fill="#c00">Ab</text>
               </g>
             </svg>)svg"),
            false},
       }) {
    const RenderViewport viewport{Vector2d(96, 96)};
    SCOPED_TRACE(source);
    const HeldMaskedDragResult held =
        RunHeldMaskedDrag(source, "#owner", "#target", Vector2d(6, 0), 1, viewport);
    EXPECT_EQ(held.fastPathFrames, patchesWithoutRebuild ? 1u : 0u);
    EXPECT_EQ(held.slowPathFrames, patchesWithoutRebuild ? 0u : 1u);
    EXPECT_EQ(held.maskedChildComposeTiles, 0);
    Vector2d referenceOffset;
    const RendererBitmap reference =
        FreshOwnerTexture(source, "#owner", "#target", Vector2d(6, 0), viewport, &referenceOffset);
    ASSERT_FALSE(held.ownerTexture.empty());
    ASSERT_FALSE(reference.empty());
    editor::tests::CompareBitmapToBitmap(held.ownerTexture, reference,
                                         "split_ineligible_owner_full_render",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(CompositorGeodeSplashTest, MaskedChildDragSkipsPiecesWhenTargetOrAboveUsesBlendMode) {
  // Pieces are rasterized independently against transparency and later drawn source-over, so a
  // non-normal mix-blend-mode in the target or above piece would blend against transparency
  // instead of earlier painted content. Decline the split and fall back to a full owner render.
  const RenderViewport viewport{Vector2d(96, 96)};
  const Vector2d step(6, 0);
  for (const auto& [label, source] :
       std::initializer_list<std::pair<const char*, std::string_view>>{
           {"target_multiply", R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
                   <rect width="96" height="96" fill="white"/>
                 </mask>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0f0"/>
                 <rect id="target" x="20" y="20" width="30" height="30" fill="#f00"
                       style="mix-blend-mode: multiply"/>
                 <circle cx="52" cy="52" r="16" fill="#00f" fill-opacity="0.5"/>
               </g>
             </svg>)svg"},
           {"target_descendant_difference", R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
                   <rect width="96" height="96" fill="white"/>
                 </mask>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0c0"/>
                 <g id="target">
                   <rect x="20" y="20" width="30" height="30" fill="#c0c"
                         style="mix-blend-mode: difference"/>
                 </g>
                 <circle cx="52" cy="52" r="16" fill="#00c" fill-opacity="0.5"/>
               </g>
             </svg>)svg"},
           {"above_difference", R"svg(
             <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
               <defs>
                 <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
                   <rect width="96" height="96" fill="white"/>
                 </mask>
               </defs>
               <g id="owner" mask="url(#m)">
                 <rect x="8" y="8" width="60" height="60" fill="#0c0"/>
                 <rect id="target" x="20" y="20" width="30" height="30" fill="#c00"/>
                 <rect x="30" y="24" width="32" height="32" fill="#0cf"
                       style="mix-blend-mode: difference"/>
               </g>
             </svg>)svg"},
       }) {
    SCOPED_TRACE(label);
    const HeldMaskedDragResult held =
        RunHeldMaskedDrag(source, "#owner", "#target", step, 1, viewport);
    EXPECT_EQ(held.maskedChildComposeTiles, 0);
    EXPECT_EQ(held.damagePatchTiles, 0);
    EXPECT_EQ(held.fastPathFrames, 0u);
    EXPECT_EQ(held.slowPathFrames, 1u);
    Vector2d referenceOffset;
    const RendererBitmap reference =
        FreshOwnerTexture(source, "#owner", "#target", step, viewport, &referenceOffset);
    ASSERT_FALSE(held.ownerTexture.empty());
    ASSERT_FALSE(reference.empty());
    EXPECT_EQ(held.ownerCanvasOffset, referenceOffset);
    editor::tests::CompareBitmapToBitmap(held.ownerTexture, reference,
                                         std::string("masked_blend_") + label + "_vs_full_owner",
                                         editor::tests::PixelmatchIdentityParams());
  }

  // Normal-blend content in the same masked layout still uses the cached piece fast path.
  const HeldMaskedDragResult eligible =
      RunHeldMaskedDrag(kSoftMaskOverlapSource, "#owner", "#target", step, 1, viewport);
  EXPECT_GT(eligible.maskedChildComposeTiles, 0);
  EXPECT_EQ(eligible.fastPathFrames, 1u);
  EXPECT_EQ(eligible.slowPathFrames, 0u);
}

TEST(CompositorGeodeSplashTest, MaskedChildDragServicesCancellationBetweenPieces) {
  const RenderViewport viewport{Vector2d(96, 96)};
  const Vector2d step(5, 3);

  auto runCancelAtYield = [&](int cancelOnYield, bool endDragBeforeRecovery) {
    SCOPED_TRACE(testing::Message() << "cancelOnYield=" << cancelOnYield
                                    << " endDragBeforeRecovery=" << endDragBeforeRecovery);
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(kSoftMaskOverlapSource, warnings);
    ASSERT_FALSE(parsed.hasError());
    SVGDocument document = std::move(parsed.result());
    document.setCanvasSize(static_cast<int>(viewport.size.x), static_cast<int>(viewport.size.y));

    Renderer renderer;
    CancellationToken token;
    int yieldCount = 0;
    bool cancelArmed = false;
    CompositorConfig config;
    config.deferFirstFrameWarmup = false;
    config.yieldBetweenTiles = [&]() {
      ++yieldCount;
      if (cancelArmed && yieldCount == cancelOnYield) {
        token.cancel();
      }
    };
    CompositorController compositor(document, renderer, config);
    ASSERT_TRUE(compositor.renderFrame(viewport, token));

    const auto owner = document.querySelector("#owner");
    const auto target = document.querySelector("#target");
    ASSERT_THAT(owner, ::testing::Optional(::testing::_));
    ASSERT_THAT(target, ::testing::Optional(::testing::_));
    const Entity ownerEntity = owner->unsafeEntityHandle().entity();
    const Entity targetEntity = target->unsafeEntityHandle().entity();

    ASSERT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::ActiveDrag),
              CompositorController::PromoteResult::OwningTilesRequired);
    const size_t baselineLayerTextureBytes = compositor.bitmapMemoryBreakdown().layerTextureBytes;

    yieldCount = 0;
    cancelArmed = true;
    target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(step));
    EXPECT_FALSE(compositor.renderFrame(viewport, token))
        << "yield-delivered cancellation between pieces must abort the frame";
    EXPECT_EQ(yieldCount, cancelOnYield)
        << "cancellation must stop before the next piece raster pass begins";
    EXPECT_EQ(compositor.lastRenderFrameStats().maskedChildComposeTileCount, 0);
    EXPECT_EQ(compositor.bitmapMemoryBreakdown().layerTextureBytes, baselineLayerTextureBytes)
        << "aborted piece build must not retain or leak partial piece snapshots";

    // The next uncancelled frame reuses the cleanly recycled offscreen renderer and completes the
    // full-render fallback for the interrupted frame.
    token.reset();
    cancelArmed = false;
    yieldCount = 0;
    if (endDragBeforeRecovery) {
      compositor.demoteEntity(targetEntity);
    }
    EXPECT_TRUE(compositor.renderFrame(viewport, token));
    EXPECT_EQ(compositor.lastRenderFrameStats().offscreenCreateCount, 0)
        << "cancellation between pieces must preserve the pooled offscreen renderer";
    EXPECT_EQ(compositor.lastRenderFrameStats().maskedChildComposeTileCount, 0);

    const CompositorLayer* ownerLayer = compositor.findLayerForTest(ownerEntity);
    ASSERT_NE(ownerLayer, nullptr);
    ASSERT_NE(ownerLayer->textureSnapshot(), nullptr);
    Vector2d referenceOffset;
    const RendererBitmap reference = FreshOwnerTexture(kSoftMaskOverlapSource, "#owner", "#target",
                                                       step, viewport, &referenceOffset);
    ASSERT_FALSE(reference.empty());
    EXPECT_EQ(ownerLayer->canvasOffset(), referenceOffset);
    editor::tests::CompareBitmapToBitmap(ownerLayer->textureSnapshot()->takeSnapshot(), reference,
                                         "masked_cancel_fallback_full_owner",
                                         editor::tests::PixelmatchIdentityParams());

    if (!endDragBeforeRecovery) {
      // A subsequent uncancelled held-drag step still builds pieces and yields between passes.
      yieldCount = 0;
      target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(step * 2.0));
      EXPECT_TRUE(compositor.renderFrame(viewport, token));
      EXPECT_EQ(compositor.lastRenderFrameStats().maskedChildComposeTileCount, 1);
      EXPECT_GE(yieldCount, 3);
      ownerLayer = compositor.findLayerForTest(ownerEntity);
      ASSERT_NE(ownerLayer, nullptr);
      ASSERT_NE(ownerLayer->textureSnapshot(), nullptr);
      Vector2d step2Offset;
      const RendererBitmap step2Reference = FreshOwnerTexture(
          kSoftMaskOverlapSource, "#owner", "#target", step * 2.0, viewport, &step2Offset);
      ASSERT_FALSE(step2Reference.empty());
      EXPECT_EQ(ownerLayer->canvasOffset(), step2Offset);
      editor::tests::CompareBitmapToBitmap(ownerLayer->textureSnapshot()->takeSnapshot(),
                                           step2Reference, "masked_cancel_retry_recomposed_owner",
                                           kRecomposedOwnerParams);
    }
  };

  // Cancel after piece 1 (`below`, before `targetPiece`) and retry held drag.
  runCancelAtYield(/*cancelOnYield=*/1, /*endDragBeforeRecovery=*/false);
  // Cancel after piece 2 (`targetPiece`, before `above`) and fall back to full owner render.
  runCancelAtYield(/*cancelOnYield=*/2, /*endDragBeforeRecovery=*/true);
}

TEST(CompositorGeodeSplashTest, MaskedChildDragPreservesOwnerCircleClip) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
      <defs>
        <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
          <rect width="96" height="96" fill="white"/>
        </mask>
      </defs>
      <g id="owner" mask="url(#m)" style="clip-path: circle(22px at 48px 48px) view-box">
        <rect x="16" y="16" width="64" height="64" fill="#0a0"/>
        <rect id="target" x="24" y="24" width="30" height="30" fill="#c00"/>
      </g>
    </svg>)svg";
  const RenderViewport viewport{Vector2d(96, 96)};
  const auto held = RunHeldMaskedDrag(kSource, "#owner", "#target", Vector2d(6, 0), 1, viewport);
  EXPECT_EQ(held.fastPathFrames, 0u);
  EXPECT_EQ(held.slowPathFrames, 1u);
  EXPECT_EQ(held.maskedChildComposeTiles, 0);
  Vector2d referenceOffset;
  const RendererBitmap reference =
      FreshOwnerTexture(kSource, "#owner", "#target", Vector2d(6, 0), viewport, &referenceOffset);
  ASSERT_FALSE(held.ownerTexture.empty());
  ASSERT_FALSE(reference.empty());
  EXPECT_EQ(held.ownerCanvasOffset, referenceOffset);
  editor::tests::CompareBitmapToBitmap(held.ownerTexture, reference,
                                       "circle_clipped_owner_drag_vs_full_render",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(CompositorGeodeSplashTest, MaskedChildDragUpdatesUseCopyOutsideTheOwner) {
  // A `use` copy of the dragged shape outside its masked owner must follow the shape on the
  // held frame, whichever path renders that frame.
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
      <defs>
        <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="48">
          <rect width="96" height="48" fill="white"/>
        </mask>
      </defs>
      <g id="owner" mask="url(#m)">
        <rect x="8" y="8" width="60" height="30" fill="#0a0"/>
        <rect id="target" x="20" y="12" width="20" height="20" fill="#c00"/>
      </g>
      <use href="#target" y="48"/>
    </svg>
  )svg";
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(kSource, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(96, 96);
  auto referenceParsed = parser::SVGParser::ParseSVG(kSource, warnings);
  ASSERT_FALSE(referenceParsed.hasError());
  SVGDocument referenceDocument = std::move(referenceParsed.result());
  referenceDocument.setCanvasSize(96, 96);
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  const RenderViewport viewport{Vector2d(96, 96)};
  compositor.renderFrame(viewport);
  const auto target = document.querySelector("#target");
  const auto referenceTarget = referenceDocument.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(referenceTarget.has_value());
  ASSERT_TRUE(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag)
          .owningTilesRequired());

  for (int step = 1; step <= 2; ++step) {
    const Transform2d moved = Transform2d::Translate(Vector2d(6.0 * step, 0));
    target->cast<SVGGraphicsElement>().setTransform(moved);
    referenceTarget->cast<SVGGraphicsElement>().setTransform(moved);
    compositor.renderFrame(viewport);
    ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation()) << "step " << step;
    Renderer referenceRenderer;
    RendererDriver(referenceRenderer).draw(referenceDocument, viewport, Transform2d());
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                         "masked_child_use_copy_outside_owner",
                                         kGeodeFlatReferenceParams);
  }
}

TEST(CompositorGeodeSplashTest, MaskedChildDragSettlesWithFullOwnerRender) {
  const RenderViewport viewport{Vector2d(96, 96)};
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(kSoftMaskOverlapSource, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(96, 96);
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  compositor.renderFrame(viewport);
  const auto owner = document.querySelector("#owner");
  const auto target = document.querySelector("#target");
  ASSERT_TRUE(owner.has_value());
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->unsafeEntityHandle().entity();
  ASSERT_TRUE(
      compositor.promoteEntity(targetEntity, InteractionHint::ActiveDrag).owningTilesRequired());
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(7.5, 2.25)));
  compositor.renderFrame(viewport);
  EXPECT_EQ(compositor.lastRenderFrameStats().maskedChildComposeTileCount, 1)
      << "A fractional held move also recomposes the owner from its pieces";

  // Releasing the pointer turns the interaction back into a selection; the committed position
  // renders the owner from its source rather than from the resampled drag pieces.
  ASSERT_TRUE(
      compositor.promoteEntity(targetEntity, InteractionHint::Selection).owningTilesRequired());
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(7.5, 2.25)));
  const CompositorController::FastPathCounters before = compositor.fastPathCountersForTesting();
  compositor.renderFrame(viewport);
  EXPECT_EQ(compositor.lastRenderFrameStats().maskedChildComposeTileCount, 0);
  EXPECT_EQ(compositor.fastPathCountersForTesting().slowPathFramesWithDirty,
            before.slowPathFramesWithDirty + 1);
  const CompositorLayer* ownerLayer =
      compositor.findLayerForTest(owner->unsafeEntityHandle().entity());
  ASSERT_NE(ownerLayer, nullptr);
  ASSERT_NE(ownerLayer->textureSnapshot(), nullptr);
  Vector2d referenceOffset;
  const RendererBitmap reference = FreshOwnerTexture(
      kSoftMaskOverlapSource, "#owner", "#target", Vector2d(7.5, 2.25), viewport, &referenceOffset);
  ASSERT_FALSE(reference.empty());
  editor::tests::CompareBitmapToBitmap(ownerLayer->textureSnapshot()->takeSnapshot(), reference,
                                       "settled_masked_child_full_owner",
                                       editor::tests::PixelmatchIdentityParams());
}

// Parses `source` at a 96 px canvas, applies `edit` to it, and returns the owner layer's texture
// from a fresh compositor: the reference for an owner tile after the same edit.
RendererBitmap FreshOwnerAfterEdit(std::string_view source,
                                   const std::function<void(SVGDocument&)>& edit) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(96, 96);
  edit(document);
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  compositor.renderFrame(RenderViewport{Vector2d(96, 96)});
  const CompositorLayer* layer =
      compositor.findLayerForTest(document.querySelector("#owner")->unsafeEntityHandle().entity());
  EXPECT_NE(layer, nullptr);
  if (layer == nullptr || layer->textureSnapshot() == nullptr) {
    return RendererBitmap{};
  }
  return layer->textureSnapshot()->takeSnapshot();
}

TEST(CompositorGeodeSplashTest, AnimatedMaskUnitsDecideWhetherAMovedChildIsPatched) {
  // The target runs off the left canvas edge, so moving it changes the owner's bounding box while
  // the owner's tile keeps its size and placement. A mask in objectBoundingBox units then changes
  // far outside the target's old and new coverage, so the owner has to be drawn in full. An
  // animation can switch the units, so each case pairs the units in effect with whether the owner
  // may be patched. The mask content stays inside the owner's bounds: it counts toward the size of
  // the owner's tile, and a tile that covers the whole canvas is never patched.
  struct Case {
    std::string_view label;
    std::string_view mask;
    int damagePatchTiles;
  };
  const RenderViewport viewport{Vector2d(96, 96)};
  const Vector2d translation(8, 0);
  for (const auto& [label, mask, damagePatchTiles] : std::initializer_list<Case>{
           {"mask_units_stay_user_space",
            R"svg(<mask id="m" maskUnits="userSpaceOnUse" maskContentUnits="userSpaceOnUse"
                        x="0" y="0" width="60" height="96">
                    <rect y="8" width="96" height="60" fill="white"/>
                    <set attributeName="maskUnits" to="userSpaceOnUse" dur="2s"/>
                  </mask>)svg",
            1},
           {"mask_units_become_bounding_box",
            R"svg(<mask id="m" maskUnits="userSpaceOnUse" maskContentUnits="userSpaceOnUse"
                        x="0" y="0" width="0.5" height="1">
                    <rect y="8" width="96" height="60" fill="white"/>
                    <set attributeName="maskUnits" to="objectBoundingBox" dur="2s"/>
                  </mask>)svg",
            0},
           {"mask_content_units_become_bounding_box",
            R"svg(<mask id="m" maskUnits="userSpaceOnUse" maskContentUnits="userSpaceOnUse"
                        x="0" y="0" width="96" height="96">
                    <rect width="0.5" height="1" fill="white"/>
                    <set attributeName="maskContentUnits" to="objectBoundingBox" dur="2s"/>
                  </mask>)svg",
            0}}) {
    SCOPED_TRACE(label);
    const std::string source =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
                <defs>)svg" +
        std::string(mask) + R"svg(</defs>
                <g id="owner" mask="url(#m)">
                  <rect x="0" y="8" width="96" height="60" fill="#0a0"/>
                  <rect id="target" x="-20" y="20" width="30" height="10" fill="#c00"/>
                </g>
              </svg>)svg";
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(source, warnings);
    ASSERT_THAT(parsed, NoParseError());
    SVGDocument document = std::move(parsed.result());
    document.setCanvasSize(96, 96);
    document.setTime(1.0);
    Renderer renderer;
    CompositorConfig config;
    config.deferFirstFrameWarmup = false;
    CompositorController compositor(document, renderer, config);
    compositor.renderFrame(viewport);
    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    ASSERT_TRUE(
        compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag)
            .owningTilesRequired());

    target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(translation));
    compositor.renderFrame(viewport);
    EXPECT_EQ(compositor.lastRenderFrameStats().damagePatchTileCount, damagePatchTiles);

    const CompositorLayer* ownerLayer = compositor.findLayerForTest(
        document.querySelector("#owner")->unsafeEntityHandle().entity());
    ASSERT_NE(ownerLayer, nullptr);
    ASSERT_NE(ownerLayer->textureSnapshot(), nullptr);
    const RendererBitmap reference =
        FreshOwnerAfterEdit(source, [&translation](SVGDocument& fresh) {
          fresh.setTime(1.0);
          fresh.querySelector("#target")->cast<SVGGraphicsElement>().setTransform(
              Transform2d::Translate(translation));
        });
    ASSERT_FALSE(reference.empty());
    editor::tests::CompareBitmapToBitmap(ownerLayer->textureSnapshot()->takeSnapshot(), reference,
                                         std::string(label) + "_vs_full_owner",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(CompositorGeodeSplashTest, MaskedChildDragRebuildsDirtyOwnerFromSource) {
  // A frame that dirties the owner and stops before rasterizing it leaves the pieces stale; the
  // next held frame must render the owner from source.
  const RenderViewport viewport{Vector2d(96, 96)};
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(kSoftMaskOverlapSource, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(96, 96);
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  compositor.renderFrame(viewport);
  const auto owner = document.querySelector("#owner");
  const auto target = document.querySelector("#target");
  auto below = document.querySelector("#below");
  ASSERT_TRUE(owner.has_value());
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(below.has_value());
  ASSERT_TRUE(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag)
          .owningTilesRequired());
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(4, 0)));
  compositor.renderFrame(viewport);
  ASSERT_EQ(compositor.lastRenderFrameStats().maskedChildComposeTileCount, 1);

  below->setAttribute("fill", "#08f");
  CancellationToken cancelled;
  cancelled.cancel();
  (void)compositor.renderFrame(viewport, cancelled);

  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(8, 0)));
  compositor.renderFrame(viewport);
  EXPECT_EQ(compositor.lastRenderFrameStats().maskedChildComposeTileCount, 0);
  const CompositorLayer* ownerLayer =
      compositor.findLayerForTest(owner->unsafeEntityHandle().entity());
  ASSERT_NE(ownerLayer, nullptr);
  ASSERT_NE(ownerLayer->textureSnapshot(), nullptr);
  EXPECT_FALSE(ownerLayer->isDirty());
  const RendererBitmap reference =
      FreshOwnerAfterEdit(kSoftMaskOverlapSource, [](SVGDocument& reference) {
        reference.querySelector("#below")->setAttribute("fill", "#08f");
        reference.querySelector("#target")->cast<SVGGraphicsElement>().setTransform(
            Transform2d::Translate(Vector2d(8, 0)));
      });
  ASSERT_FALSE(reference.empty());
  editor::tests::CompareBitmapToBitmap(ownerLayer->textureSnapshot()->takeSnapshot(), reference,
                                       "dirty_owner_rebuilt_from_source",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(CompositorGeodeSplashTest, MaskedChildDragKeepsSlowPathWhenDescendantMovesToo) {
  // Moving the target dirties only the target, so a dirty descendant is an edit of its own.
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
      <defs>
        <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
          <rect width="96" height="96" fill="white"/>
        </mask>
      </defs>
      <g id="owner" mask="url(#m)">
        <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
        <g id="target">
          <rect id="child" x="20" y="20" width="20" height="20" fill="#c00"/>
          <rect x="44" y="44" width="10" height="10" fill="#00c"/>
        </g>
      </g>
    </svg>)svg";
  const RenderViewport viewport{Vector2d(96, 96)};
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(kSource, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(96, 96);
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  compositor.renderFrame(viewport);
  const auto target = document.querySelector("#target");
  const auto child = document.querySelector("#child");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(child.has_value());
  ASSERT_TRUE(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag)
          .owningTilesRequired());
  const CompositorController::FastPathCounters before = compositor.fastPathCountersForTesting();
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(6, 0)));
  child->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(0, 5)));
  compositor.renderFrame(viewport);
  EXPECT_EQ(compositor.lastRenderFrameStats().maskedChildComposeTileCount, 0);
  EXPECT_EQ(compositor.fastPathCountersForTesting().fastPathFrames, before.fastPathFrames);
  const CompositorLayer* ownerLayer =
      compositor.findLayerForTest(document.querySelector("#owner")->unsafeEntityHandle().entity());
  ASSERT_NE(ownerLayer, nullptr);
  ASSERT_NE(ownerLayer->textureSnapshot(), nullptr);
  const RendererBitmap reference = FreshOwnerAfterEdit(kSource, [](SVGDocument& reference) {
    reference.querySelector("#target")->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(6, 0)));
    reference.querySelector("#child")->cast<SVGGraphicsElement>().setTransform(
        Transform2d::Translate(Vector2d(0, 5)));
  });
  ASSERT_FALSE(reference.empty());
  editor::tests::CompareBitmapToBitmap(ownerLayer->textureSnapshot()->takeSnapshot(), reference,
                                       "descendant_moved_with_target",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(CompositorGeodeSplashTest, MaskedChildDragSettlesOnNextFrameWithoutAMove) {
  // A release that leaves the target where the last held frame put it settles on the next frame:
  // the owner renders from source instead of keeping the recomposed tile.
  const RenderViewport viewport{Vector2d(96, 96)};
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(kSoftMaskOverlapSource, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(96, 96);
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  compositor.renderFrame(viewport);
  const auto owner = document.querySelector("#owner");
  const auto target = document.querySelector("#target");
  ASSERT_TRUE(owner.has_value());
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(
      compositor.promoteEntity(target->unsafeEntityHandle().entity(), InteractionHint::ActiveDrag)
          .owningTilesRequired());
  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(7.5, 2.25)));
  compositor.renderFrame(viewport);
  ASSERT_EQ(compositor.lastRenderFrameStats().maskedChildComposeTileCount, 1);
  compositor.renderFrame(viewport);
  const CompositorLayer* ownerLayer =
      compositor.findLayerForTest(owner->unsafeEntityHandle().entity());
  ASSERT_NE(ownerLayer, nullptr);
  ASSERT_NE(ownerLayer->textureSnapshot(), nullptr);
  Vector2d referenceOffset;
  const RendererBitmap reference = FreshOwnerTexture(
      kSoftMaskOverlapSource, "#owner", "#target", Vector2d(7.5, 2.25), viewport, &referenceOffset);
  ASSERT_FALSE(reference.empty());
  editor::tests::CompareBitmapToBitmap(ownerLayer->textureSnapshot()->takeSnapshot(), reference,
                                       "idle_settled_masked_child_full_owner",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(CompositorGeodeSplashTest, MaskedChildDragFollowsSingleActiveDragAcrossPromoteOrder) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
      <defs>
        <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="96" height="96">
          <rect width="96" height="96" fill="white"/>
        </mask>
      </defs>
      <rect id="other" x="70" y="70" width="20" height="20" fill="#888"/>
      <rect id="other2" x="4" y="70" width="20" height="20" fill="#444"/>
      <g id="owner" mask="url(#m)">
        <rect x="8" y="8" width="60" height="60" fill="#0a0"/>
        <rect id="target" x="20" y="20" width="20" height="20" fill="#c00"/>
      </g>
    </svg>)svg";
  const RenderViewport viewport{Vector2d(96, 96)};
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(kSource, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(96, 96);
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  compositor.renderFrame(viewport);
  const Entity target = document.querySelector("#target")->unsafeEntityHandle().entity();
  const Entity other = document.querySelector("#other")->unsafeEntityHandle().entity();
  const Entity other2 = document.querySelector("#other2")->unsafeEntityHandle().entity();
  auto targetElement = document.querySelector("#target")->cast<SVGGraphicsElement>();

  // A selection promoted alongside the drag, in either order, leaves the drag on the fast path.
  for (int step = 1; step <= 4; ++step) {
    if (step % 2 == 0) {
      ASSERT_TRUE(compositor.promoteEntity(other, InteractionHint::Selection).promotedLayer());
      ASSERT_TRUE(
          compositor.promoteEntity(target, InteractionHint::ActiveDrag).owningTilesRequired());
    } else {
      ASSERT_TRUE(
          compositor.promoteEntity(target, InteractionHint::ActiveDrag).owningTilesRequired());
      ASSERT_TRUE(compositor.promoteEntity(other, InteractionHint::Selection).promotedLayer());
    }
    targetElement.setTransform(Transform2d::Translate(Vector2d(2.0 * step, 0)));
    compositor.renderFrame(viewport);
    EXPECT_EQ(compositor.lastRenderFrameStats().maskedChildComposeTileCount, 1) << "step " << step;
  }

  // Two active-drag entities are a multi-selection drag: the owner renders from source.
  ASSERT_TRUE(compositor.promoteEntity(target, InteractionHint::ActiveDrag).owningTilesRequired());
  ASSERT_TRUE(compositor.promoteEntity(other2, InteractionHint::ActiveDrag).promotedLayer());
  targetElement.setTransform(Transform2d::Translate(Vector2d(10, 0)));
  compositor.renderFrame(viewport);
  EXPECT_EQ(compositor.lastRenderFrameStats().maskedChildComposeTileCount, 0);
}

TEST(CompositorGeodeSplashTest, MaskedChildHeldDragAtTwiceScaleMatchesFullOwner) {
  const RenderViewport viewport{Vector2d(192, 192)};
  constexpr int kSteps = 2;
  const Vector2d step(5, 3);
  const HeldMaskedDragResult held =
      RunHeldMaskedDrag(kSoftMaskOverlapSource, "#owner", "#target", step, kSteps, viewport);
  EXPECT_EQ(held.fastPathFrames, static_cast<std::uint64_t>(kSteps));
  EXPECT_EQ(held.maskedChildComposeTiles, kSteps);
  Vector2d referenceOffset;
  const RendererBitmap reference =
      FreshOwnerTexture(kSoftMaskOverlapSource, "#owner", "#target",
                        step * static_cast<double>(kSteps), viewport, &referenceOffset);
  ASSERT_FALSE(held.ownerTexture.empty());
  ASSERT_FALSE(reference.empty());
  EXPECT_EQ(held.ownerCanvasOffset, referenceOffset);
  editor::tests::CompareBitmapToBitmap(
      held.ownerTexture, reference, "twice_scale_recomposed_vs_full_owner", kRecomposedOwnerParams);
}

TEST(CompositorGeodeSplashTest, FilteredSiblingDisablesMaskedOwnerDamagePatch) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
      <defs>
        <mask id="m" maskUnits="userSpaceOnUse" maskContentUnits="userSpaceOnUse"
              x="0" y="0" width="96" height="96">
          <rect width="96" height="96" fill="white"/>
        </mask>
        <filter id="blur"><feGaussianBlur stdDeviation="2"/></filter>
      </defs>
      <g id="owner" mask="url(#m)">
        <rect id="target" x="10" y="10" width="20" height="20" fill="red"/>
        <circle id="filtered" cx="70" cy="70" r="12" fill="blue" filter="url(#blur)"/>
      </g>
    </svg>
  )svg";
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(kSource, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(96, 96);
  auto referenceParsed = parser::SVGParser::ParseSVG(kSource, warnings);
  ASSERT_FALSE(referenceParsed.hasError());
  SVGDocument referenceDocument = std::move(referenceParsed.result());
  referenceDocument.setCanvasSize(96, 96);
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  const RenderViewport viewport{Vector2d(96, 96)};
  compositor.renderFrame(viewport);
  const auto owner = document.querySelector("#owner");
  const auto target = document.querySelector("#target");
  const auto referenceTarget = referenceDocument.querySelector("#target");
  ASSERT_TRUE(owner.has_value());
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(referenceTarget.has_value());
  const Entity ownerEntity = owner->unsafeEntityHandle().entity();
  const CompositorLayer* ownerLayer = compositor.findLayerForTest(ownerEntity);
  ASSERT_NE(ownerLayer, nullptr);
  const std::uint64_t generationBefore = ownerLayer->generation();

  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(8, 0)));
  referenceTarget->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(8, 0)));
  compositor.renderFrame(viewport);
  ownerLayer = compositor.findLayerForTest(ownerEntity);
  ASSERT_NE(ownerLayer, nullptr);
  EXPECT_GT(ownerLayer->generation(), generationBefore);
  EXPECT_EQ(compositor.lastRenderFrameStats().damagePatchTileCount, 0)
      << "A filtered sibling may sample outside the patch, so the whole masked owner must render";
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());

  Renderer referenceRenderer;
  RendererDriver(referenceRenderer).draw(referenceDocument, viewport, Transform2d());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), referenceRenderer.takeSnapshot(),
                                       "filtered_sibling_owner_fallback",
                                       kGeodeFlatReferenceParams);
}

TEST(CompositorGeodeSplashTest, FilteredMaskContentDisablesOwnerDamagePatch) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="96" height="96" viewBox="0 0 96 96">
      <defs>
        <filter id="blur"><feGaussianBlur stdDeviation="2"/></filter>
        <mask id="m" maskUnits="userSpaceOnUse" maskContentUnits="userSpaceOnUse"
              x="0" y="0" width="96" height="96">
          <g filter="url(#blur)"><rect width="96" height="96" fill="white"/></g>
        </mask>
      </defs>
      <g id="owner" mask="url(#m)">
        <rect id="target" x="10" y="10" width="20" height="20" fill="red"/>
        <rect x="40" y="40" width="20" height="20" fill="blue"/>
      </g>
    </svg>
  )svg";
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(kSource, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(96, 96);
  auto referenceParsed = parser::SVGParser::ParseSVG(kSource, warnings);
  ASSERT_FALSE(referenceParsed.hasError());
  SVGDocument referenceDocument = std::move(referenceParsed.result());
  referenceDocument.setCanvasSize(96, 96);
  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  const RenderViewport viewport{Vector2d(96, 96)};
  compositor.renderFrame(viewport);
  const auto owner = document.querySelector("#owner");
  const auto target = document.querySelector("#target");
  const auto referenceTarget = referenceDocument.querySelector("#target");
  ASSERT_TRUE(owner.has_value());
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(referenceTarget.has_value());
  const Entity ownerEntity = owner->unsafeEntityHandle().entity();
  const CompositorLayer* ownerLayer = compositor.findLayerForTest(ownerEntity);
  ASSERT_NE(ownerLayer, nullptr);
  const std::uint64_t generationBefore = ownerLayer->generation();

  target->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(8, 0)));
  referenceTarget->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(8, 0)));
  compositor.renderFrame(viewport);
  ownerLayer = compositor.findLayerForTest(ownerEntity);
  ASSERT_NE(ownerLayer, nullptr);
  EXPECT_GT(ownerLayer->generation(), generationBefore);
  EXPECT_EQ(compositor.lastRenderFrameStats().damagePatchTileCount, 0)
      << "Filtered mask content can sample outside the damage viewport";
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  Renderer referenceRenderer;
  CompositorController fresh(referenceDocument, referenceRenderer, config);
  fresh.renderFrame(viewport);
  const auto freshOwner = referenceDocument.querySelector("#owner");
  ASSERT_TRUE(freshOwner.has_value());
  const CompositorLayer* freshLayer =
      fresh.findLayerForTest(freshOwner->unsafeEntityHandle().entity());
  ASSERT_NE(freshLayer, nullptr);
  ASSERT_NE(ownerLayer->textureSnapshot(), nullptr);
  ASSERT_NE(freshLayer->textureSnapshot(), nullptr);
  editor::tests::CompareBitmapToBitmap(
      ownerLayer->textureSnapshot()->takeSnapshot(), freshLayer->textureSnapshot()->takeSnapshot(),
      "filtered_mask_owner_full_fallback", editor::tests::PixelmatchIdentityParams());
}

TEST(CompositorGeodeSplashTest, RetinaSelectionKeepsCompleteVisibleTilesForFirstDrag) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(3072, 2048);

  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  compositor.setSkipMainComposeDuringSplit(true);
  RenderViewport visibleViewport;
  visibleViewport.size = Vector2d(2056, 1456);
  visibleViewport.devicePixelRatio = 1.0;
  const Transform2d visibleSurface = Transform2d::Translate(Vector2d(-508, -296));
  compositor.renderFrame(visibleViewport, visibleSurface);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());

  auto letter = document.querySelector("#letter-G");
  ASSERT_TRUE(letter.has_value());
  const Entity letterEntity = letter->unsafeEntityHandle().entity();
  ASSERT_TRUE(compositor.promoteEntity(letterEntity, InteractionHint::Selection));
  compositor.renderFrame(visibleViewport, visibleSurface);
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.lastRenderFrameStats().textureAllocationFailureCount, 0);

  ASSERT_TRUE(compositor.promoteEntity(letterEntity, InteractionHint::ActiveDrag));
  letter->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(8, 0)));
  compositor.renderFrame(visibleViewport, visibleSurface);
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.lastRenderFrameStats().textureAllocationFailureCount, 0);
  EXPECT_EQ(compositor.lastRenderFrameStats().cachedTileCount, 0)
      << "The first pointer move should translate the retained G tile without rebuilding static "
         "segments";
  const auto tiles = compositor.snapshotTilesForUpload();
  EXPECT_THAT(tiles, ::testing::Contains(::testing::Truly([](const CompositorTile& tile) {
                return tile.isDragTarget && tile.textureSnapshot != nullptr &&
                       tile.canvasFromBitmap.isTranslation() &&
                       tile.canvasFromBitmap.translation().x > 0.0;
              })));
}

TEST(CompositorGeodeSplashTest, PublishesTilesForFullArtworkOnColdFrame) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());

  Renderer renderer;
  ASSERT_TRUE(renderer.requiresTextureSnapshotPresentation());
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(1536, 1024);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);
  const auto tiles = compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::All);
  EXPECT_THAT(tiles, ::testing::Not(::testing::IsEmpty()))
      << "allocation failures=" << compositor.lastRenderFrameStats().textureAllocationFailureCount;
  EXPECT_THAT(tiles, ::testing::Contains(::testing::Truly([](const CompositorTile& tile) {
                return tile.textureSnapshot != nullptr || !tile.bitmap.empty();
              })));
}

TEST(CompositorGeodeSplashTest, AuxiliaryTextPreviewDoesNotDepleteSplashTiles) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());

  Renderer renderer;
  auto preview = renderer.createOffscreenInstance();
  ASSERT_NE(preview, nullptr);
  auto previewParsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 196 24"><text x="1" y="18" font-size="16">Preview</text></svg>)",
      warnings);
  ASSERT_FALSE(previewParsed.hasError());
  SVGDocument previewDocument = std::move(previewParsed.result());
  previewDocument.setCanvasSize(196, 24);
  RenderViewport previewViewport;
  previewViewport.size = Vector2d(196, 24);
  previewViewport.devicePixelRatio = 1.0;
  renderer.beginFrameResourceScope();
  RendererDriver(*preview).draw(previewDocument, previewViewport, Transform2d());
  ASSERT_FALSE(preview->takeSnapshot().empty());
  renderer.endFrameResourceScope();

  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(1536, 1024);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);
  const auto tiles = compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::All);
  EXPECT_THAT(tiles, ::testing::Not(::testing::IsEmpty()))
      << "allocation failures=" << compositor.lastRenderFrameStats().textureAllocationFailureCount;
}

TEST(CompositorGeodeSplashTest, RepeatedAuxiliaryTextPreviewsPreserveSplashTiles) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());

  Renderer renderer;
  auto preview = renderer.createOffscreenInstance();
  ASSERT_NE(preview, nullptr);
  RenderViewport previewViewport;
  previewViewport.size = Vector2d(196, 24);
  previewViewport.devicePixelRatio = 1.0;
  for (int index = 0; index < 32; ++index) {
    auto previewParsed = parser::SVGParser::ParseSVG(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 196 24"><text x="1" y="18">Preview</text></svg>)",
        warnings);
    ASSERT_FALSE(previewParsed.hasError());
    SVGDocument previewDocument = std::move(previewParsed.result());
    previewDocument.setCanvasSize(196, 24);
    renderer.beginFrameResourceScope();
    RendererDriver(*preview).draw(previewDocument, previewViewport, Transform2d());
    const RendererBitmap bitmap = preview->takeSnapshot();
    renderer.endFrameResourceScope();
    ASSERT_FALSE(bitmap.empty()) << "auxiliary preview " << index;
  }

  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(1536, 1024);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);
  EXPECT_THAT(compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::All),
              ::testing::Not(::testing::IsEmpty()))
      << "allocation failures=" << compositor.lastRenderFrameStats().textureAllocationFailureCount;
}

TEST(CompositorGeodeSplashTest, RetinaScalePublishesTilesWithinSurfaceBudget) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(3072, 2048);

  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(3072, 2048);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);
  const auto tiles = compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::All);
  EXPECT_THAT(tiles, ::testing::Not(::testing::IsEmpty()))
      << "allocation failures=" << compositor.lastRenderFrameStats().textureAllocationFailureCount;
}

TEST(CompositorGeodeSplashTest, RetinaViewportCropPublishesTiles) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(3072, 2048);

  Renderer renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(2056, 1456);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport, Transform2d::Translate(-508.0, -296.0));
  const auto tiles = compositor.snapshotTilesForUpload(CompositorTileBitmapPayload::All);
  EXPECT_THAT(tiles, ::testing::Not(::testing::IsEmpty()))
      << "allocation failures=" << compositor.lastRenderFrameStats().textureAllocationFailureCount;
}

TEST(CompositorGeodeSplashTest, SelectionBudgetRefusalDoesNotMakePartialTilesPresentable) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(1536, 1024);

  RendererGeode renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport visibleViewport;
  visibleViewport.size = Vector2d(1536, 1024);
  visibleViewport.devicePixelRatio = 1.0;
  compositor.renderFrame(visibleViewport);
  const auto previouslyPresentedTiles = compositor.snapshotTilesForUpload();
  ASSERT_GT(previouslyPresentedTiles.size(), 4u);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());

  const auto letter = document.querySelector("#letter-G");
  ASSERT_TRUE(letter.has_value());
  ASSERT_TRUE(
      compositor.promoteEntity(letter->unsafeEntityHandle().entity(), InteractionHint::Selection));
  renderer.setSurfaceBudgetForTesting(/*maximumSurfaces=*/256,
                                      /*maximumBytes=*/8u * 1024u * 1024u);
  RenderViewport prewarmViewport;
  prewarmViewport.size = Vector2d(1536, 1024);
  prewarmViewport.devicePixelRatio = 1.0;
  compositor.renderFrame(prewarmViewport);

  EXPECT_GT(compositor.lastRenderFrameStats().textureAllocationFailureCount, 0);
  EXPECT_FALSE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_FALSE(previouslyPresentedTiles.empty())
      << "the last complete frame must remain available while selected tiles cannot be allocated";
}

// Renders one overview frame of \p source with \p config, then reports the retained pixels and the
// admission result for a letter that has not been selected before.
void PromoteFreshLetterAfterOverviewFrame(std::string_view source, const CompositorConfig& config,
                                          CompositorController::BitmapMemoryBreakdown* retained,
                                          CompositorController::PromoteResult* result) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(1536, 1024);
  RendererGeode renderer;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(1536, 1024);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());
  *retained = compositor.bitmapMemoryBreakdown();
  const auto letter = document.querySelector("#letter-G");
  ASSERT_TRUE(letter.has_value());
  *result =
      compositor.promoteEntity(letter->unsafeEntityHandle().entity(), InteractionHint::Selection);
}

TEST(CompositorGeodeSplashTest, RetainedTexturesDoNotCountAgainstTheHeapBitmapBudget) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  constexpr size_t kHeapBitmapBudget = 1u * 1024u * 1024u;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  config.heapBitmapBudgetBytes = kHeapBitmapBudget;

  CompositorController::BitmapMemoryBreakdown retained;
  CompositorController::PromoteResult result{CompositorController::PromoteResult::InvalidEntity};
  ASSERT_NO_FATAL_FAILURE(
      PromoteFreshLetterAfterOverviewFrame(source.contents, config, &retained, &result));

  ASSERT_GT(retained.segmentTextureBytes + retained.layerTextureBytes, kHeapBitmapBudget)
      << "The retained tiles must exceed the heap bitmap budget for this case to mean anything";
  ASSERT_LT(retained.segmentBitmapBytes + retained.layerBitmapBytes, kHeapBitmapBudget);
  EXPECT_EQ(result, CompositorController::PromoteResult::PromotedLayer)
      << "GPU textures do not live in the heap, so they must not exhaust the heap bitmap budget";
}

TEST(CompositorGeodeSplashTest, RetainedTexturesCountAgainstTheTotalBudget) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  constexpr size_t kRetainedBudget = 1u * 1024u * 1024u;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  config.retainedMemoryBudgetBytes = kRetainedBudget;

  CompositorController::BitmapMemoryBreakdown retained;
  CompositorController::PromoteResult result{CompositorController::PromoteResult::InvalidEntity};
  ASSERT_NO_FATAL_FAILURE(
      PromoteFreshLetterAfterOverviewFrame(source.contents, config, &retained, &result));

  ASSERT_GT(retained.segmentTextureBytes + retained.layerTextureBytes, kRetainedBudget);
  EXPECT_EQ(result, CompositorController::PromoteResult::MemoryLimit);
}

TEST(CompositorGeodeSplashTest, AdmissionReservesOneCanvasSizedSurface) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  // The helper renders a 1536x1024 canvas at device scale 1.
  constexpr size_t kCanvasBytes = 1536u * 1024u * 4u;
  const auto retainedTotal = [](const CompositorController::BitmapMemoryBreakdown& retained) {
    return retained.segmentBitmapBytes + retained.segmentTextureBytes + retained.layerBitmapBytes +
           retained.layerTextureBytes;
  };
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  // The three controllers must retain identical tiles, so the tile partition cannot depend on
  // measured raster time.
  config.dynamicImmediateStaticSpans = false;

  CompositorController::BitmapMemoryBreakdown retained;
  CompositorController::PromoteResult result{CompositorController::PromoteResult::InvalidEntity};
  ASSERT_NO_FATAL_FAILURE(
      PromoteFreshLetterAfterOverviewFrame(source.contents, config, &retained, &result));
  ASSERT_EQ(result, CompositorController::PromoteResult::PromotedLayer);
  const size_t retainedBytes = retainedTotal(retained);
  ASSERT_GT(retainedBytes, 0u);

  // The retained tiles fit under this threshold, but a canvas-sized frame target beside them does
  // not.
  config.retainedMemoryBudgetBytes = retainedBytes + kCanvasBytes;
  ASSERT_NO_FATAL_FAILURE(
      PromoteFreshLetterAfterOverviewFrame(source.contents, config, &retained, &result));
  ASSERT_EQ(retainedTotal(retained), retainedBytes);
  EXPECT_EQ(result, CompositorController::PromoteResult::MemoryLimit)
      << "Admission must leave room for one canvas-sized frame target beside the retained tiles";

  config.retainedMemoryBudgetBytes = retainedBytes + kCanvasBytes + 1u;
  ASSERT_NO_FATAL_FAILURE(
      PromoteFreshLetterAfterOverviewFrame(source.contents, config, &retained, &result));
  ASSERT_EQ(retainedTotal(retained), retainedBytes);
  EXPECT_EQ(result, CompositorController::PromoteResult::PromotedLayer);
}

// Renders \p document through \p compositor on a whole-document canvas of \p canvasSize, with
// the document content scaled by \p zoom about the canvas origin.
void RenderWholeDocumentAt(SVGDocument& document, CompositorController& compositor,
                           const Vector2i& canvasSize, double zoom = 1.0) {
  document.setCanvasSize(canvasSize.x, canvasSize.y);
  RenderViewport viewport;
  viewport.size = Vector2d(canvasSize.x, canvasSize.y);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport, Transform2d::Scale(zoom));
}

/// The splash with a compositor whose admission threshold is exactly what the tiles and frame
/// target of a whole-document \p fullCanvas reach, so a promotion there is refused.
struct SplashAtFullCanvasThreshold {
  /// Sets up the compositor; call through `ASSERT_NO_FATAL_FAILURE`.
  void init(std::string_view source, const Vector2i& fullCanvas) {
    CompositorConfig config;
    config.deferFirstFrameWarmup = false;
    config.dynamicImmediateStaticSpans = false;
    {
      SVGDocument measured;
      ASSERT_NO_FATAL_FAILURE(ParseSplash(source, measured));
      CompositorController compositor(measured, renderer, config);
      RenderWholeDocumentAt(measured, compositor, fullCanvas);
      config.retainedMemoryBudgetBytes =
          compositor.totalBitmapMemory() +
          static_cast<size_t>(fullCanvas.x) * static_cast<size_t>(fullCanvas.y) * 4u;
    }
    ASSERT_NO_FATAL_FAILURE(ParseSplash(source, document));
    compositor.emplace(document, renderer, config);
    const auto letter = document.querySelector("#letter-G");
    ASSERT_THAT(letter, ::testing::Optional(::testing::_));
    entity = letter->unsafeEntityHandle().entity();
  }

  /// Parses @p source into @p document; call through `ASSERT_NO_FATAL_FAILURE`.
  static void ParseSplash(std::string_view source, SVGDocument& document) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = parser::SVGParser::ParseSVG(source, warnings);
    ASSERT_FALSE(parsed.hasError());
    document = std::move(parsed.result());
  }

  RendererGeode renderer;
  SVGDocument document;
  std::optional<CompositorController> compositor;
  Entity entity = entt::null;
};

// A promotion requested after a small frame, such as the editor's low-resolution overview, is
// admitted against that frame's small tiles and canvas. Any number of frames at that size may
// follow before the full-size one; the full-size frame must not rasterize the promotion.
TEST(CompositorGeodeSplashTest, PromotionAdmittedOnASmallerCanvasIsWithdrawnByALargerFrame) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  const Vector2i fullCanvas(384, 256);
  const Vector2i overviewCanvas(96, 64);
  SplashAtFullCanvasThreshold splash;
  ASSERT_NO_FATAL_FAILURE(splash.init(source.contents, fullCanvas));
  CompositorController& compositor = *splash.compositor;

  RenderWholeDocumentAt(splash.document, compositor, fullCanvas);
  ASSERT_EQ(compositor.promoteEntity(splash.entity, InteractionHint::Selection),
            CompositorController::PromoteResult::MemoryLimit);
  RenderWholeDocumentAt(splash.document, compositor, overviewCanvas);
  ASSERT_EQ(compositor.promoteEntity(splash.entity, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);
  // The editor's worker renders the same request again after a promotion it added.
  RenderWholeDocumentAt(splash.document, compositor, overviewCanvas);
  ASSERT_THAT(compositor.isPromoted(splash.entity), ::testing::IsTrue())
      << "Frames at the admitted size keep the promotion";

  RenderWholeDocumentAt(splash.document, compositor, fullCanvas);
  EXPECT_THAT(compositor.isPromoted(splash.entity), ::testing::IsFalse())
      << "A promotion admitted against the overview canvas must not be rasterized at the full one";
  EXPECT_EQ(compositor.promoteEntity(splash.entity, InteractionHint::Selection),
            CompositorController::PromoteResult::MemoryLimit)
      << "Requested again, the promotion is admitted against the full canvas's own tiles";
}

// The editor's canvas stops growing above a moderate zoom while the content keeps scaling: a
// promotion admitted at one zoom is re-checked when the next frame zooms in.
TEST(CompositorGeodeSplashTest, PromotionAdmittedAtALowerZoomIsWithdrawnByAZoomIn) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  const Vector2i canvas(384, 256);
  SplashAtFullCanvasThreshold splash;
  ASSERT_NO_FATAL_FAILURE(splash.init(source.contents, canvas));
  CompositorController& compositor = *splash.compositor;

  RenderWholeDocumentAt(splash.document, compositor, canvas, /*zoom=*/0.25);
  ASSERT_EQ(compositor.promoteEntity(splash.entity, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);
  RenderWholeDocumentAt(splash.document, compositor, canvas, /*zoom=*/1.0);
  EXPECT_THAT(compositor.isPromoted(splash.entity), ::testing::IsFalse())
      << "The same canvas at a higher zoom holds larger tiles than the admission measured";
  EXPECT_EQ(compositor.promoteEntity(splash.entity, InteractionHint::Selection),
            CompositorController::PromoteResult::MemoryLimit);
}

// Withdrawing is a re-evaluation, not a refusal, and only a larger raster triggers it: a held
// promotion survives a smaller frame and the return to its own raster, and a withdrawn one is
// admitted again when the larger raster has room.
TEST(CompositorGeodeSplashTest, AdmittedPromotionSurvivesSmallerFramesAndIsReadmittedWhenItFits) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  SVGDocument document;
  ASSERT_NO_FATAL_FAILURE(SplashAtFullCanvasThreshold::ParseSplash(source.contents, document));
  RendererGeode renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  const Entity entity = document.querySelector("#letter-G")->unsafeEntityHandle().entity();

  RenderWholeDocumentAt(document, compositor, Vector2i(384, 256));
  ASSERT_EQ(compositor.promoteEntity(entity, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);
  RenderWholeDocumentAt(document, compositor, Vector2i(96, 64));
  RenderWholeDocumentAt(document, compositor, Vector2i(384, 256), /*zoom=*/0.5);
  RenderWholeDocumentAt(document, compositor, Vector2i(384, 256));
  EXPECT_THAT(compositor.isPromoted(entity), ::testing::IsTrue())
      << "Smaller frames and the return to the admitted raster keep the promotion";

  RenderWholeDocumentAt(document, compositor, Vector2i(768, 512));
  ASSERT_THAT(compositor.isPromoted(entity), ::testing::IsFalse());
  EXPECT_EQ(compositor.promoteEntity(entity, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);
  RenderWholeDocumentAt(document, compositor, Vector2i(768, 512));
  EXPECT_THAT(compositor.isPromoted(entity), ::testing::IsTrue());
  EXPECT_THAT(compositor.hasCompleteTileSetForPresentation(), ::testing::IsTrue());
}

// Native admission must bound new interaction layers by what one full tile rebuild can allocate
// (`RendererSurfaceBudget::kMaximumBytes`), using the default `CompositorConfig` with no
// `retainedMemoryBudgetBytes` override.
TEST(CompositorGeodeSplashTest, NativeAdmissionBoundsPromotionsByFullRebuildSurfaceBudget) {
  std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="2048" height="2048">)svg";
  // 17 full-canvas isolated layers * (2048 * 2048 * 4 = 16 MiB) = 272 MiB > 256 MiB.
  for (int i = 0; i < 17; ++i) {
    source +=
        R"svg(<g opacity="0.5"><rect x="0" y="0" width="2048" height="2048" fill="#123456"/></g>)svg";
  }
  source +=
      R"svg(<rect id="target" x="10" y="10" width="100" height="100" fill="#ff0000"/></svg>)svg";

  SVGDocument document;
  ASSERT_NO_FATAL_FAILURE(SplashAtFullCanvasThreshold::ParseSplash(source, document));
  document.setCanvasSize(2048, 2048);

  RendererGeode renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  ASSERT_FALSE(config.retainedMemoryBudgetBytes.has_value());
  CompositorController compositor(document, renderer, config);

  RenderViewport viewport;
  viewport.size = Vector2d(2048, 2048);
  viewport.devicePixelRatio = 1.0;
  // Converge across frames since a single rebuild caps at RendererSurfaceBudget::kMaximumBytes.
  for (int frame = 0; frame < 6 && !compositor.hasCompleteTileSetForPresentation(); ++frame) {
    compositor.renderFrame(viewport);
  }
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());

  constexpr size_t kCanvasBytes = 2048u * 2048u * 4u;
  ASSERT_GE(compositor.totalBitmapMemory() + kCanvasBytes, RendererSurfaceBudget::kMaximumBytes);

  const auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->unsafeEntityHandle().entity();
  EXPECT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::MemoryLimit);
  EXPECT_FALSE(compositor.isPromoted(targetEntity));

  // Force a full rebuild (pan at fixed scale) and verify clean convergence without any
  // interaction-layer promotion.
  const Transform2d pan = Transform2d::Translate(1.0, 0.0);
  for (int frame = 0; frame < 6; ++frame) {
    compositor.renderFrame(viewport, pan);
    if (compositor.hasCompleteTileSetForPresentation()) {
      break;
    }
  }
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_FALSE(compositor.isPromoted(targetEntity));
}

// An interaction promotion admitted at a fixed canvas size and zoom must be withdrawn when a pan
// at that same canvas size and zoom brings heavy mandatory layers onto the canvas and grows
// retained memory past the admission budget.
TEST(CompositorGeodeSplashTest, InteractionPromotionWithdrawnWhenPanGrowsRetainedTilesPastBudget) {
  std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="200">)svg";
  source += R"svg(<rect id="target" x="20" y="20" width="40" height="40" fill="#2244cc"/>)svg";
  // Six off-canvas mandatory isolated layers that come onto the canvas when panned by (-600, 0).
  for (int i = 0; i < 6; ++i) {
    source +=
        R"svg(<g opacity="0.5"><rect x="600" y="0" width="300" height="200" fill="#cc4422"/></g>)svg";
  }
  source += "</svg>";

  constexpr Vector2i kCanvas(300, 200);
  constexpr size_t kCanvasBytes =
      static_cast<size_t>(kCanvas.x) * static_cast<size_t>(kCanvas.y) * 4u;
  RenderViewport viewport;
  viewport.size = Vector2d(kCanvas.x, kCanvas.y);
  viewport.devicePixelRatio = 1.0;

  SVGDocument document;
  ASSERT_NO_FATAL_FAILURE(SplashAtFullCanvasThreshold::ParseSplash(source, document));
  document.setCanvasSize(kCanvas.x, kCanvas.y);

  RendererGeode renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  config.dynamicImmediateStaticSpans = false;
  // Room for the sparse initial view + target promotion + frame target, but not the 6 panned-in
  // full-canvas isolated layers (~6 * kCanvasBytes).
  config.retainedMemoryBudgetBytes = 4u * kCanvasBytes;
  CompositorController compositor(document, renderer, config);

  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());

  const auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->unsafeEntityHandle().entity();
  ASSERT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);

  // Render to settle at the admitted raster; the promotion must stay promoted.
  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.isPromoted(targetEntity));
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());

  // Pan at fixed canvas size and fixed zoom to bring the heavy mandatory layers onto the canvas.
  const Transform2d pan = Transform2d::Translate(-600.0, 0.0);
  compositor.renderFrame(viewport, pan);
  EXPECT_FALSE(compositor.isPromoted(targetEntity))
      << "Panning heavy mandatory layers onto the canvas at fixed zoom must withdraw the "
         "interaction promotion";
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::MemoryLimit)
      << "Re-promoting at the same panned view must be refused without thrashing";

  // Verify the rendered frame matches a fresh render at the same pan.
  const RendererBitmap pannedFrame = renderer.takeSnapshot();
  ASSERT_FALSE(pannedFrame.empty());

  SVGDocument referenceDoc;
  ASSERT_NO_FATAL_FAILURE(SplashAtFullCanvasThreshold::ParseSplash(source, referenceDoc));
  referenceDoc.setCanvasSize(kCanvas.x, kCanvas.y);
  RendererGeode referenceRenderer;
  CompositorController referenceCompositor(referenceDoc, referenceRenderer, config);
  referenceCompositor.renderFrame(viewport, pan);
  referenceCompositor.renderFrame(viewport, pan);
  ASSERT_TRUE(referenceCompositor.hasCompleteTileSetForPresentation());
  const RendererBitmap freshFrame = referenceRenderer.takeSnapshot();
  ASSERT_FALSE(freshFrame.empty());
  editor::tests::CompareBitmapToBitmap(pannedFrame, freshFrame, "pan_withdrawn_promotion_vs_fresh",
                                       editor::tests::PixelmatchIdentityParams());

  // Panning back to the sparse region clears the cached refusal and allows promotion again.
  compositor.renderFrame(viewport, Transform2d());
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);
}

// An interaction promotion admitted on a sparse document at a fixed canvas size and zoom must be
// withdrawn when a DOM edit adds heavy mandatory layers and grows retained memory past the
// admission budget.
TEST(CompositorGeodeSplashTest,
     InteractionPromotionWithdrawnWhenDomEditGrowsRetainedTilesPastBudget) {
  constexpr std::string_view kSparseSource = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="300" height="200">
  <rect id="target" x="20" y="20" width="40" height="40" fill="#2244cc"/>
</svg>)svg";

  constexpr Vector2i kCanvas(300, 200);
  constexpr size_t kCanvasBytes =
      static_cast<size_t>(kCanvas.x) * static_cast<size_t>(kCanvas.y) * 4u;
  RenderViewport viewport;
  viewport.size = Vector2d(kCanvas.x, kCanvas.y);
  viewport.devicePixelRatio = 1.0;

  SVGDocument document;
  ASSERT_NO_FATAL_FAILURE(SplashAtFullCanvasThreshold::ParseSplash(kSparseSource, document));
  document.setCanvasSize(kCanvas.x, kCanvas.y);

  RendererGeode renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  config.dynamicImmediateStaticSpans = false;
  config.retainedMemoryBudgetBytes = 4u * kCanvasBytes;
  CompositorController compositor(document, renderer, config);

  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());

  const auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->unsafeEntityHandle().entity();
  ASSERT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);

  // Render to settle at the admitted raster; the promotion must stay promoted.
  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.isPromoted(targetEntity));
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());

  // Edit the DOM: add 6 full-canvas isolated layers so retained memory exceeds the budget.
  std::vector<SVGGElement> addedGroups;
  for (int i = 0; i < 6; ++i) {
    SVGGElement group = SVGGElement::Create(document);
    group.setStyle("opacity: 0.5");
    SVGRectElement rect = SVGRectElement::Create(document);
    rect.setX(Lengthd(0));
    rect.setY(Lengthd(0));
    rect.setWidth(Lengthd(kCanvas.x));
    rect.setHeight(Lengthd(kCanvas.y));
    rect.setStyle("fill: #cc4422");
    group.appendChild(rect);
    document.svgElement().appendChild(group);
    addedGroups.push_back(group);
  }

  compositor.renderFrame(viewport);
  EXPECT_FALSE(compositor.isPromoted(targetEntity))
      << "Adding heavy mandatory layers via DOM edit at fixed zoom must withdraw the interaction "
         "promotion";
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::MemoryLimit)
      << "Re-promoting after DOM growth must be refused without thrashing";

  // Verify the rendered frame matches a fresh render of the mutated document.
  const RendererBitmap editedFrame = renderer.takeSnapshot();
  ASSERT_FALSE(editedFrame.empty());

  std::string mutatedSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="200">)svg";
  mutatedSource +=
      R"svg(<rect id="target" x="20" y="20" width="40" height="40" fill="#2244cc"/>)svg";
  for (int i = 0; i < 6; ++i) {
    mutatedSource +=
        R"svg(<g style="opacity: 0.5"><rect x="0" y="0" width="300" height="200" style="fill: #cc4422"/></g>)svg";
  }
  mutatedSource += "</svg>";

  SVGDocument referenceDoc;
  ASSERT_NO_FATAL_FAILURE(SplashAtFullCanvasThreshold::ParseSplash(mutatedSource, referenceDoc));
  referenceDoc.setCanvasSize(kCanvas.x, kCanvas.y);
  RendererGeode referenceRenderer;
  CompositorController referenceCompositor(referenceDoc, referenceRenderer, config);
  referenceCompositor.renderFrame(viewport);
  referenceCompositor.renderFrame(viewport);
  ASSERT_TRUE(referenceCompositor.hasCompleteTileSetForPresentation());
  const RendererBitmap freshFrame = referenceRenderer.takeSnapshot();
  ASSERT_FALSE(freshFrame.empty());
  editor::tests::CompareBitmapToBitmap(editedFrame, freshFrame, "edit_withdrawn_promotion_vs_fresh",
                                       editor::tests::PixelmatchIdentityParams());

  // Removing the added layers clears the cached refusal and allows promotion again.
  for (SVGGElement& group : addedGroups) {
    document.svgElement().removeChild(group);
  }
  compositor.renderFrame(viewport);
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.promoteEntity(targetEntity, InteractionHint::Selection),
            CompositorController::PromoteResult::PromotedLayer);
}

TEST(CompositorGeodeSplashTest, ZoomedSelectionFallsBackToCompleteOwningTiles) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source.contents, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(1536, 1024);
  RendererGeode renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(1536, 1024);
  viewport.devicePixelRatio = 1.0;
  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());

  const auto letter = document.querySelector("#letter-G");
  ASSERT_TRUE(letter.has_value());
  const Entity entity = letter->unsafeEntityHandle().entity();
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::Selection));

  // Promotion used the overview geometry. The same raster dimensions at a new zoom can make the
  // full-object tile too large even though all owning/static tiles remain viewport bounded.
  const Transform2d zoom = Transform2d::Scale(40.0);
  const CompositorLayer* selectedLayer = compositor.findLayerForTest(entity);
  ASSERT_NE(selectedLayer, nullptr);
  const LayerRasterGeometry selectedAtZoom = ComputeLayerRasterGeometry(
      renderer, document.registry(), selectedLayer->firstEntity(), selectedLayer->lastEntity(),
      viewport, zoom, /*retainFullInteractionBounds=*/true);
  ASSERT_TRUE(selectedAtZoom.interactionBoundsRejected);
  compositor.renderFrame(viewport, zoom);
  EXPECT_FALSE(compositor.isPromoted(entity));
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.lastRenderFrameStats().textureAllocationFailureCount, 0);
  EXPECT_EQ(compositor.promoteEntity(entity, InteractionHint::Selection),
            CompositorController::PromoteResult::MemoryLimit);

  // A return to the overview can promote again, even though the raster dimensions are unchanged.
  compositor.renderFrame(viewport);
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_TRUE(compositor.promoteEntity(entity, InteractionHint::Selection));
}

TEST(CompositorGeodeSplashTest, FilteredDragCrossingArtboardReturnsToOwningTile) {
  constexpr std::string_view source = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="264" height="100">
  <defs><filter id="blur"><feGaussianBlur stdDeviation="4"/></filter></defs>
  <g id="glow" filter="url(#blur)">
    <circle cx="150" cy="50" r="20" fill="yellow"/>
  </g>
</svg>)svg";
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(264, 100);
  RendererGeode renderer;
  CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  CompositorController compositor(document, renderer, config);
  RenderViewport viewport;
  viewport.size = Vector2d(264, 100);
  compositor.renderFrame(viewport);

  const auto glow = document.querySelector("#glow");
  ASSERT_TRUE(glow.has_value());
  const Entity entity = glow->unsafeEntityHandle().entity();
  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::Selection));
  compositor.renderFrame(viewport);
  ASSERT_TRUE(compositor.hasCompleteTileSetForPresentation());
  const RendererBitmap beforeDrag = renderer.takeSnapshot();
  ASSERT_FALSE(beforeDrag.empty());

  ASSERT_TRUE(compositor.promoteEntity(entity, InteractionHint::ActiveDrag));
  glow->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(100.0, 0.0));
  compositor.renderFrame(viewport);
  EXPECT_FALSE(compositor.isPromoted(entity));
  EXPECT_NE(compositor.findLayerForTest(entity), nullptr)
      << "the mandatory filtered owner must replace the full-object interaction tile";
  EXPECT_TRUE(compositor.hasCompleteTileSetForPresentation());
  EXPECT_EQ(compositor.lastRenderFrameStats().textureAllocationFailureCount, 0);

  // Compare the held frame against a fresh compositor in the same Geode mode. A nonempty but
  // stale mandatory owner would satisfy the topology checks above while showing old pixels.
  auto referenceParsed = parser::SVGParser::ParseSVG(source, warnings);
  ASSERT_FALSE(referenceParsed.hasError());
  SVGDocument referenceDocument = std::move(referenceParsed.result());
  referenceDocument.setCanvasSize(264, 100);
  const auto referenceGlow = referenceDocument.querySelector("#glow");
  ASSERT_TRUE(referenceGlow.has_value());
  referenceGlow->cast<SVGGraphicsElement>().setTransform(Transform2d::Translate(100.0, 0.0));
  RendererGeode referenceRenderer;
  CompositorController referenceCompositor(referenceDocument, referenceRenderer, config);
  referenceCompositor.renderFrame(viewport);
  // The first frame is a flat cold draw; advance to the cached-tile composition mode used by
  // the held compositor frame before comparing their final pixels.
  referenceCompositor.renderFrame(viewport);
  ASSERT_TRUE(referenceCompositor.hasCompleteTileSetForPresentation());
  const RendererBitmap heldFrame = renderer.takeSnapshot();
  const RendererBitmap freshFrame = referenceRenderer.takeSnapshot();
  ASSERT_FALSE(heldFrame.empty());
  ASSERT_FALSE(freshFrame.empty());
  int movedPixels = 0;
  editor::tests::CompareBitmapToBitmap(heldFrame, beforeDrag, "filtered_glow_held_move_signal",
                                       editor::tests::BitmapGoldenCompareParams{
                                           .threshold = 0.0f,
                                           .maxMismatchedPixels = std::numeric_limits<int>::max(),
                                           .includeAntiAliasing = true,
                                       },
                                       &movedPixels);
  EXPECT_GT(movedPixels, 100);
  editor::tests::CompareBitmapToBitmap(heldFrame, freshFrame, "filtered_glow_held_vs_fresh",
                                       editor::tests::PixelmatchIdentityParams());

  const CompositorLayer* heldOwner = compositor.findLayerForTest(entity);
  const CompositorLayer* freshOwner =
      referenceCompositor.findLayerForTest(referenceGlow->unsafeEntityHandle().entity());
  ASSERT_NE(heldOwner, nullptr);
  ASSERT_NE(freshOwner, nullptr);
  ASSERT_NE(heldOwner->textureSnapshot(), nullptr);
  ASSERT_NE(freshOwner->textureSnapshot(), nullptr);
  EXPECT_EQ(heldOwner->canvasOffset(), freshOwner->canvasOffset());
  editor::tests::CompareBitmapToBitmap(
      heldOwner->textureSnapshot()->takeSnapshot(), freshOwner->textureSnapshot()->takeSnapshot(),
      "filtered_glow_held_owner_vs_fresh", editor::tests::PixelmatchIdentityParams());
  EXPECT_EQ(compositor.promoteEntity(entity, InteractionHint::ActiveDrag),
            CompositorController::PromoteResult::OwningTilesRequired);
}

// A zoomed, scrolled editor view rasterizes through a fractional scale and offset. The compose
// transform of an unmoved tile then carries rounding instead of exact identity, which must not stop
// a masked child's held drag from updating its owner tile incrementally.
TEST(CompositorGeodeSplashTest, MaskedChildHeldDragStaysIncrementalUnderFractionalSurfaceScale) {
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  RenderViewport viewport;
  viewport.size = Vector2d(1536, 1024);
  viewport.devicePixelRatio = 1.0;
  constexpr int kSteps = 3;
  struct Surface {
    const char* label;
    Transform2d surfaceFromCanvas;
  };
  for (const Surface& surface :
       {Surface{"translate_then_scale_1_1",
                Transform2d::Translate(-264.0, -191.0) * Transform2d::Scale(1.1)},
        Surface{"scale_1_5_then_translate",
                Transform2d::Scale(1.5) * Transform2d::Translate(-33.3, -77.7)}}) {
    SCOPED_TRACE(surface.label);
    {
      // This face sits inside a clipped crystal, so its drag patches the damaged rectangle.
      SCOPED_TRACE("damage patch");
      const Vector2d step(4, 0);
      const HeldMaskedDragResult held =
          RunHeldMaskedDrag(source.contents, "#cavity-artwork", "#central-crown-face-3", step,
                            kSteps, viewport, surface.surfaceFromCanvas);
      EXPECT_EQ(held.fastPathFrames, static_cast<std::uint64_t>(kSteps));
      EXPECT_EQ(held.slowPathFrames, 0u);
      EXPECT_EQ(held.damagePatchTiles, kSteps)
          << "each held move must patch its damage instead of re-rasterizing the owner tile";
      Vector2d referenceOffset;
      const RendererBitmap reference =
          FreshOwnerTexture(source.contents, "#cavity-artwork", "#central-crown-face-3",
                            step * static_cast<double>(kSteps), viewport, &referenceOffset,
                            surface.surfaceFromCanvas);
      ASSERT_FALSE(held.ownerTexture.empty());
      ASSERT_FALSE(reference.empty());
      EXPECT_THAT(held.ownerCanvasOffset, Vector2Eq(referenceOffset.x, referenceOffset.y));
      editor::tests::CompareBitmapToBitmap(
          held.ownerTexture, reference, std::string(surface.label) + "_damage_patch_vs_full_owner",
          editor::tests::PixelmatchIdentityParams());
    }
    {
      // This facet has a plain path to the owner, so its drag recomposes the owner from pieces.
      SCOPED_TRACE("pieces");
      const Vector2d step(12, 0);
      const HeldMaskedDragResult held =
          RunHeldMaskedDrag(source.contents, "#cavity-artwork", "#cavity-facet-001", step, kSteps,
                            viewport, surface.surfaceFromCanvas);
      EXPECT_EQ(held.fastPathFrames, static_cast<std::uint64_t>(kSteps));
      EXPECT_EQ(held.slowPathFrames, 0u);
      EXPECT_EQ(held.maskedChildComposeTiles, kSteps)
          << "each held move must recompose the owner from its pieces";
      Vector2d referenceOffset;
      const RendererBitmap reference =
          FreshOwnerTexture(source.contents, "#cavity-artwork", "#cavity-facet-001",
                            step * static_cast<double>(kSteps), viewport, &referenceOffset,
                            surface.surfaceFromCanvas);
      ASSERT_FALSE(held.ownerTexture.empty());
      ASSERT_FALSE(reference.empty());
      EXPECT_THAT(held.ownerCanvasOffset, Vector2Eq(referenceOffset.x, referenceOffset.y));
      editor::tests::CompareBitmapToBitmap(held.ownerTexture, reference,
                                           std::string(surface.label) + "_pieces_vs_full_owner",
                                           kRecomposedOwnerParams);
    }
  }
}

}  // namespace
}  // namespace donner::svg::compositor
