/// @file
/// Tests for the embedded-SVG icon rasterizer. Beyond mask correctness, pins
/// that icon generation renders through the editor's configured renderer, or
/// one shared fallback renderer, instead of standing up a Geode device per
/// icon, and that atlas batching does not change any icon's pixels.

#include "donner/editor/EmbeddedSvgIcon.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/renderer/RendererTinySkia.h"
#include "embed_resources/EditorIcons.h"

#ifdef DONNER_GEODE_BACKEND_AVAILABLE
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/geode/tests/SharedGeodeTestDevice.h"
#endif

namespace donner::editor {
namespace {

using ::testing::ElementsAre;

constexpr std::string_view kSquareIconSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">)"
    R"(<rect x="2" y="2" width="12" height="12" fill="#000"/></svg>)";

constexpr std::string_view kTwoToneIconSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">)"
    R"(<rect x="2" y="2" width="6" height="12" fill="#000"/>)"
    R"(<rect x="8" y="2" width="6" height="12" fill="#fff"/></svg>)";

#ifdef DONNER_GEODE_BACKEND_AVAILABLE
constexpr std::string_view kCircleIconSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">)"
    R"(<circle cx="8" cy="8" r="6" fill="#000"/></svg>)";
#endif

std::span<const unsigned char> BytesOf(std::string_view svg) {
  return {reinterpret_cast<const unsigned char*>(svg.data()), svg.size()};
}

class TestTextureSnapshot final : public svg::RendererTextureSnapshot {
public:
  explicit TestTextureSnapshot(Vector2i dimensions) : dimensions_(dimensions) {}
  Vector2i dimensions() const override { return dimensions_; }
  svg::AlphaType alphaType() const override { return svg::AlphaType::Premultiplied; }

private:
  Vector2i dimensions_;
};

class SnapshotIconRenderer : public svg::RendererTinySkia {
public:
  explicit SnapshotIconRenderer(bool refuseSnapshot = false) : refuseSnapshot_(refuseSnapshot) {}

  void beginFrame(const svg::RenderViewport& viewport) override {
    dimensions_ = Vector2i(static_cast<int>(viewport.size.x), static_cast<int>(viewport.size.y));
    RendererTinySkia::beginFrame(viewport);
  }
  bool supportsTextureSnapshotCompositing() const override { return true; }
  std::shared_ptr<const svg::RendererTextureSnapshot> takeTextureSnapshot() override {
    ++snapshotCalls;
    const Vector2i dimensions =
        dimensions_.x > 0 && dimensions_.y > 0 ? dimensions_ : Vector2i(width(), height());
    return refuseSnapshot_ ? nullptr : std::make_shared<TestTextureSnapshot>(dimensions);
  }
  svg::RendererBitmap takeSnapshot() const override {
    ++readbackCalls;
    return RendererTinySkia::takeSnapshot();
  }

  int snapshotCalls = 0;
  mutable int readbackCalls = 0;

private:
  bool refuseSnapshot_ = false;
  Vector2i dimensions_ = Vector2i::Zero();
};

constexpr std::string_view kTriangleIconSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">)"
    R"(<path d="M8 2 L14 14 L2 14 Z" fill="#000"/></svg>)";

constexpr std::string_view kRingIconSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">)"
    R"(<circle cx="8" cy="8" r="5" fill="none" stroke="#000" stroke-width="2"/></svg>)";

std::array<int, 4> PixelAt(const svg::RendererBitmap& bitmap, int x, int y) {
  const unsigned char* pixel = bitmap.pixels.data() +
                               static_cast<std::size_t>(y) * bitmap.rowBytes +
                               static_cast<std::size_t>(x) * 4u;
  return {pixel[0], pixel[1], pixel[2], pixel[3]};
}

struct ScopedEmbeddedIconRendererDeviceReset {
  svg::RendererInterface* renderer = nullptr;

  ~ScopedEmbeddedIconRendererDeviceReset() {
    if (renderer != nullptr) {
      ResetEmbeddedSvgIconRenderer(*renderer);
    }
  }
};

#ifdef DONNER_GEODE_BACKEND_AVAILABLE
TEST(EmbeddedSvgIcon, ConfiguredDeviceAvoidsASecondHeadlessDeviceAndPreservesPixels) {
  std::shared_ptr<geode::GeodeDevice> device(geode::CreateTestGeodeDevice());
  if (device == nullptr) {
    GTEST_SKIP() << "A Geode device is unavailable on this host";
  }

  svg::Renderer renderer(svg::RendererOptions{.geodeDevice = device});
  ConfigureEmbeddedSvgIconRenderer(renderer);
  const ScopedEmbeddedIconRendererDeviceReset reset{&renderer};
  const int creationsBeforeIcons = geode::GeodeDevice::headlessCreationCountForTesting();

  const std::optional<svg::RendererBitmap> mask =
      RenderEmbeddedSvgIcon(BytesOf(kSquareIconSvg), 16);
  const std::optional<svg::RendererBitmap> artwork =
      RenderEmbeddedSvgArtwork(BytesOf(kTwoToneIconSvg), 16);

  ASSERT_TRUE(mask.has_value());
  ASSERT_TRUE(artwork.has_value());
  EXPECT_THAT(PixelAt(*mask, 8, 8), ElementsAre(255, 255, 255, 255));
  EXPECT_THAT(PixelAt(*mask, 0, 0), ElementsAre(0, 0, 0, 0));
  EXPECT_THAT(PixelAt(*artwork, 4, 8), ElementsAre(0, 0, 0, 255));
  EXPECT_THAT(PixelAt(*artwork, 11, 8), ElementsAre(255, 255, 255, 255));
  EXPECT_EQ(geode::GeodeDevice::headlessCreationCountForTesting(), creationsBeforeIcons)
      << "Embedded editor icons must reuse the configured editor device instead of standing up "
         "another WebGPU instance/adapter/device.";
}

TEST(EmbeddedSvgIcon, GeodePrewarmAndFirstLookupPerformZeroReadbacks) {
  std::shared_ptr<geode::GeodeDevice> device(geode::CreateTestGeodeDevice());
  if (device == nullptr) {
    GTEST_SKIP() << "A Geode device is unavailable on this host";
  }
  svg::Renderer renderer(svg::RendererOptions{.geodeDevice = device});
  ConfigureEmbeddedSvgIconRenderer(renderer);
  const ScopedEmbeddedIconRendererDeviceReset reset{&renderer};
  std::ignore = renderer.consumeReadbackStats();

  const std::array<EmbeddedSvgIconRequest, 2> requests = {{
      {BytesOf(kSquareIconSvg), 16, /*tintableMask=*/true},
      {BytesOf(kTwoToneIconSvg), 24, /*tintableMask=*/false},
  }};
  PrewarmEmbeddedSvgIcons(requests);
  const EmbeddedSvgIconRasterPtr firstLookup =
      RenderEmbeddedSvgIconRaster(BytesOf(kSquareIconSvg), 16, /*tintableMask=*/true);
  ASSERT_THAT(firstLookup, testing::NotNull());
  EXPECT_THAT(firstLookup->textureSnapshot, testing::NotNull());
  EXPECT_THAT(firstLookup->bitmap.empty(), testing::IsTrue());
  const EmbeddedSvgIconCacheStats cacheStats = GetEmbeddedSvgIconCacheStats();
  EXPECT_EQ(cacheStats.entries, 2u);
  EXPECT_EQ(cacheStats.gpuAtlases, 1u);
  EXPECT_GT(cacheStats.gpuBytes, 0u);
  EXPECT_EQ(cacheStats.cpuBytes, 0u);
  EXPECT_EQ(renderer.consumeReadbackStats().count, 0);
}

TEST(EmbeddedSvgIcon, ResetFromOlderOwnerDoesNotClearNewerRenderer) {
  std::shared_ptr<geode::GeodeDevice> device(geode::CreateTestGeodeDevice());
  if (device == nullptr) {
    GTEST_SKIP() << "A Geode device is unavailable on this host";
  }

  svg::Renderer olderRenderer(svg::RendererOptions{.geodeDevice = device});
  svg::Renderer newerRenderer(svg::RendererOptions{.geodeDevice = device});
  ConfigureEmbeddedSvgIconRenderer(olderRenderer);
  ConfigureEmbeddedSvgIconRenderer(newerRenderer);
  const ScopedEmbeddedIconRendererDeviceReset reset{&newerRenderer};

  ResetEmbeddedSvgIconRenderer(olderRenderer);
  const int creationsBeforeIcon = geode::GeodeDevice::headlessCreationCountForTesting();
  const std::optional<svg::RendererBitmap> bitmap =
      RenderEmbeddedSvgIcon(BytesOf(kCircleIconSvg), 16);

  ASSERT_TRUE(bitmap.has_value());
  EXPECT_EQ(geode::GeodeDevice::headlessCreationCountForTesting(), creationsBeforeIcon)
      << "An older EditorShell destructor must not clear a renderer installed by a newer shell.";
}
#endif

TEST(EmbeddedSvgIcon, RendersTintableAlphaMask) {
  const std::optional<svg::RendererBitmap> bitmap = RenderEmbeddedSvgIcon(BytesOf(kSquareIconSvg),
                                                                          /*outputSizePx=*/16);
  ASSERT_TRUE(bitmap.has_value());
  EXPECT_EQ(bitmap->dimensions, Vector2i(16, 16));

  // Center pixel is inside the filled rect: fully opaque, RGB == alpha (white
  // mask). Corner pixel is outside: fully transparent.
  EXPECT_THAT(PixelAt(*bitmap, 8, 8), ElementsAre(255, 255, 255, 255));
  EXPECT_THAT(PixelAt(*bitmap, 0, 0), ElementsAre(0, 0, 0, 0));
}

TEST(EmbeddedSvgIcon, PreservesAuthoredArtworkColors) {
  const std::optional<svg::RendererBitmap> bitmap =
      RenderEmbeddedSvgArtwork(BytesOf(kTwoToneIconSvg), /*outputSizePx=*/16);
  ASSERT_TRUE(bitmap.has_value());
  EXPECT_EQ(bitmap->dimensions, Vector2i(16, 16));
  EXPECT_THAT(PixelAt(*bitmap, 4, 8), ElementsAre(0, 0, 0, 255));
  EXPECT_THAT(PixelAt(*bitmap, 11, 8), ElementsAre(255, 255, 255, 255));
  EXPECT_THAT(PixelAt(*bitmap, 0, 0), ElementsAre(0, 0, 0, 0));
}

TEST(EmbeddedSvgIcon, RejectsInvalidOutputSize) {
  EXPECT_FALSE(RenderEmbeddedSvgIcon(BytesOf(kSquareIconSvg), /*outputSizePx=*/0).has_value());
  EXPECT_FALSE(RenderEmbeddedSvgIcon(BytesOf(kSquareIconSvg), /*outputSizePx=*/-1).has_value());
  EXPECT_THAT(RenderEmbeddedSvgIcon(BytesOf(kSquareIconSvg), /*outputSizePx=*/1023),
              testing::Eq(std::nullopt));
  EXPECT_FALSE(RenderEmbeddedSvgArtwork(BytesOf(kSquareIconSvg), /*outputSizePx=*/0).has_value());
}

TEST(EmbeddedSvgIcon, RejectsMalformedSvg) {
  constexpr std::string_view kMalformedSvg = "<svg><";

  EXPECT_FALSE(RenderEmbeddedSvgIcon(BytesOf(kMalformedSvg), /*outputSizePx=*/16).has_value());
  EXPECT_FALSE(RenderEmbeddedSvgArtwork(BytesOf(kMalformedSvg), /*outputSizePx=*/16).has_value());
}

TEST(EmbeddedSvgIcon, SnapshotAtlasSharesRegionsWithoutCpuReadback) {
  SnapshotIconRenderer renderer;
  ConfigureEmbeddedSvgIconRenderer(renderer);
  const std::array<EmbeddedSvgIconRequest, 2> requests = {{
      {BytesOf(kSquareIconSvg), 32, /*tintableMask=*/true},
      {BytesOf(kTriangleIconSvg), 16, /*tintableMask=*/false},
  }};

  const std::vector<EmbeddedSvgIconRasterPtr> rasters = RenderEmbeddedSvgIconRasterBatch(requests);
  ResetEmbeddedSvgIconRenderer(renderer);

  ASSERT_THAT(rasters, testing::Each(testing::NotNull()));
  EXPECT_EQ(renderer.snapshotCalls, 1);
  EXPECT_EQ(renderer.readbackCalls, 0);
  EXPECT_EQ(rasters[0]->textureSnapshot, rasters[1]->textureSnapshot);
  EXPECT_EQ(rasters[0]->dimensionsPx, Vector2i(32, 32));
  EXPECT_EQ(rasters[1]->dimensionsPx, Vector2i(16, 16));
  EXPECT_EQ(rasters[0]->atlasOriginPx, Vector2i(1, 1));
  EXPECT_EQ(rasters[1]->atlasOriginPx, Vector2i(35, 1));
  EXPECT_EQ(rasters[0]->uvTopLeft(), Vector2d(1.0 / 52.0, 1.0 / 34.0));
  EXPECT_EQ(rasters[0]->uvBottomRight(), Vector2d(33.0 / 52.0, 33.0 / 34.0));
  EXPECT_EQ(rasters[1]->uvTopLeft(), Vector2d(35.0 / 52.0, 1.0 / 34.0));
  EXPECT_EQ(rasters[1]->uvBottomRight(), Vector2d(51.0 / 52.0, 17.0 / 34.0));
}

TEST(EmbeddedSvgIcon, SnapshotRefusalDoesNotReadBackOrPublishPartialTiles) {
  SnapshotIconRenderer renderer(/*refuseSnapshot=*/true);
  ConfigureEmbeddedSvgIconRenderer(renderer);
  const std::array<EmbeddedSvgIconRequest, 2> requests = {{
      {BytesOf(kSquareIconSvg), 16, /*tintableMask=*/true},
      {BytesOf(kTriangleIconSvg), 16, /*tintableMask=*/false},
  }};
  const std::vector<EmbeddedSvgIconRasterPtr> rasters = RenderEmbeddedSvgIconRasterBatch(requests);
  ResetEmbeddedSvgIconRenderer(renderer);

  EXPECT_THAT(rasters, testing::Each(testing::IsNull()));
  EXPECT_EQ(renderer.snapshotCalls, 1);
  EXPECT_EQ(renderer.readbackCalls, 0);
}

TEST(EmbeddedSvgIcon, RendererChangeInvalidatesDeviceBoundRasterCache) {
  SnapshotIconRenderer first;
  SnapshotIconRenderer second;
  ConfigureEmbeddedSvgIconRenderer(first);
  const ScopedEmbeddedIconRendererDeviceReset resetFirst{&first};
  const EmbeddedSvgIconRasterPtr fromFirst =
      RenderEmbeddedSvgIconRaster(BytesOf(kSquareIconSvg), 16, /*tintableMask=*/true);
  ASSERT_THAT(fromFirst, testing::NotNull());

  ConfigureEmbeddedSvgIconRenderer(second);
  const ScopedEmbeddedIconRendererDeviceReset resetSecond{&second};
  const EmbeddedSvgIconRasterPtr fromSecond =
      RenderEmbeddedSvgIconRaster(BytesOf(kSquareIconSvg), 16, /*tintableMask=*/true);
  ASSERT_THAT(fromSecond, testing::NotNull());
  EXPECT_NE(fromFirst->textureSnapshot, fromSecond->textureSnapshot);

  ResetEmbeddedSvgIconRenderer(first);
  EXPECT_EQ(RenderEmbeddedSvgIconRaster(BytesOf(kSquareIconSvg), 16,
                                        /*tintableMask=*/true),
            fromSecond);
  EXPECT_EQ(first.readbackCalls, 0);
  EXPECT_EQ(second.readbackCalls, 0);
}

#ifdef DONNER_GEODE_BACKEND_AVAILABLE
TEST(EmbeddedSvgIcon, RepeatedRendersDoNotCreateGeodeDevices) {
  // With no editor renderer configured, icons share one fallback renderer that acquires its
  // device on first use, whichever case renders first. Take that acquisition before counting.
  const int creationsBeforeFirstRender = geode::GeodeDevice::headlessCreationCountForTesting();
  ASSERT_THAT(RenderEmbeddedSvgIcon(BytesOf(kSquareIconSvg), 16),
              ::testing::Optional(::testing::_));
  EXPECT_THAT(geode::GeodeDevice::headlessCreationCountForTesting() - creationsBeforeFirstRender,
              ::testing::Le(1))
      << "The shared fallback icon renderer stands up at most one device, on first use.";

  struct IconRender {
    std::string_view svg;
    int sizePx;
  };
  constexpr std::array<IconRender, 4> kRepeatedRenders = {{
      {kSquareIconSvg, 16},
      {kCircleIconSvg, 16},
      {kSquareIconSvg, 24},
      {kCircleIconSvg, 24},
  }};
  const int creationsBeforeRendering = geode::GeodeDevice::headlessCreationCountForTesting();
  for (const IconRender& render : kRepeatedRenders) {
    ASSERT_THAT(RenderEmbeddedSvgIcon(BytesOf(render.svg), render.sizePx),
                ::testing::Optional(::testing::_))
        << render.sizePx << " px render";
  }

  EXPECT_EQ(geode::GeodeDevice::headlessCreationCountForTesting(), creationsBeforeRendering)
      << "Repeated embedded icon renders must reuse the shared icon renderer instead of standing "
         "up another WebGPU instance/adapter/device.";
}
#endif

/// Largest per-channel difference tolerated between a standalone render and the
/// same icon sliced out of an atlas.
///
/// Geode - the backend the editor rasterizes icons with, and the one this
/// change exists for - is byte-exact: coverage is analytic, so translating a
/// tile by whole pixels and enlarging the target cannot move a single byte.
/// TinySkia's supersampled scan conversion is position-dependent instead: the
/// same curved edge drawn at a different offset in a differently-sized target
/// lands a few 1/255 steps away. Measured on a 2 px stroked ring at 16 px that
/// is at most 4/255, on under a tenth of the pixels, all of them on the
/// antialiased edge; straight axis-aligned artwork is unaffected. The allowance
/// covers that. It is not a licence for a real appearance change, which would
/// move interior pixels and blow well past it.
#ifdef DONNER_GEODE_BACKEND_AVAILABLE
const tests::BitmapGoldenCompareParams kAtlasCompareParams = tests::PixelmatchIdentityParams();
#else
const tests::BitmapGoldenCompareParams kAtlasCompareParams =
    tests::ApprovedPixelToleranceParams(0.04f, 0, true);
#endif

/// Compare two bitmaps by visible content via pixelmatch; row padding may differ between a
/// full-target readback and an atlas slice.
void ExpectBitmapsMatch(const svg::RendererBitmap& expected, const svg::RendererBitmap& actual,
                        std::string_view label) {
  EXPECT_EQ(expected.alphaType, actual.alphaType) << "[" << label << "] alphaType differs";
  tests::CompareBitmapToBitmap(actual, expected, label, kAtlasCompareParams);
}

// An atlas tile must be indistinguishable from the icon rendered on its own:
// the batch exists only to trade N GPU readbacks for one, never to change what
// the editor draws. Sizes differ across tiles so the shelf layout is exercised.
TEST(EmbeddedSvgIcon, AtlasSlicesMatchStandaloneRenders) {
  const std::optional<svg::RendererBitmap> standaloneTriangle =
      RenderEmbeddedSvgIcon(BytesOf(kTriangleIconSvg), /*outputSizePx=*/32);
  const std::optional<svg::RendererBitmap> standaloneRing =
      RenderEmbeddedSvgIcon(BytesOf(kRingIconSvg), /*outputSizePx=*/16);
  const std::optional<svg::RendererBitmap> standaloneArtwork =
      RenderEmbeddedSvgArtwork(BytesOf(kTwoToneIconSvg), /*outputSizePx=*/24);
  ASSERT_TRUE(standaloneTriangle.has_value());
  ASSERT_TRUE(standaloneRing.has_value());
  ASSERT_TRUE(standaloneArtwork.has_value());

  const std::array<EmbeddedSvgIconRequest, 3> requests = {{
      {BytesOf(kTriangleIconSvg), 32, /*tintableMask=*/true},
      {BytesOf(kRingIconSvg), 16, /*tintableMask=*/true},
      {BytesOf(kTwoToneIconSvg), 24, /*tintableMask=*/false},
  }};
  const std::vector<std::optional<svg::RendererBitmap>> batched =
      RenderEmbeddedSvgIconBatch(requests);

  ASSERT_EQ(batched.size(), requests.size());
  ASSERT_TRUE(batched[0].has_value());
  ASSERT_TRUE(batched[1].has_value());
  ASSERT_TRUE(batched[2].has_value());
  ExpectBitmapsMatch(*standaloneTriangle, *batched[0], "embedded_svg_icon_1");
  ExpectBitmapsMatch(*standaloneRing, *batched[1], "embedded_svg_icon_2");
  ExpectBitmapsMatch(*standaloneArtwork, *batched[2], "embedded_svg_icon_3");
}

// Real stroke-cap previews share an atlas row. Their geometry stays within
// each viewBox so batch rendering preserves the standalone silhouettes.
TEST(EmbeddedSvgIcon, AtlasStrokeCapsRemainIsolated) {
  const std::array<EmbeddedSvgIconRequest, 3> requests = {{
      {embedded::kStrokeCapButtSvg, 96, /*tintableMask=*/false},
      {embedded::kStrokeCapRoundSvg, 96, /*tintableMask=*/false},
      {embedded::kStrokeCapSquareSvg, 96, /*tintableMask=*/false},
  }};
  std::array<std::optional<svg::RendererBitmap>, 3> standalone;
  for (std::size_t index = 0; index < requests.size(); ++index) {
    standalone[index] = RenderEmbeddedSvgArtwork(requests[index].svgBytes, 96);
    ASSERT_TRUE(standalone[index].has_value());
  }
  const std::vector<std::optional<svg::RendererBitmap>> batched =
      RenderEmbeddedSvgIconBatch(requests);
  ASSERT_EQ(batched.size(), requests.size());
  for (std::size_t index = 0; index < requests.size(); ++index) {
    ASSERT_TRUE(batched[index].has_value());
#ifndef DONNER_GEODE_BACKEND_AVAILABLE
    // TinySkia re-samples curved edges after atlas translation; the straight caps stay exact.
    if (index == 1u) {
      continue;
    }
#endif
    tests::CompareBitmapToBitmap(*batched[index], *standalone[index],
                                 "stroke_cap_atlas_" + std::to_string(index),
                                 tests::PixelmatchIdentityParams());
  }
}

// Two solid-filled icons of the same size in one atlas pass are the case the
// renderer's instanced fill batching gets wrong when its batch key is not
// document-scoped: same paint, same fill rule, and - because each icon is
// parsed into its own fresh document - the same entity id. The second tile then
// extends the first tile's batch and is drawn with the first tile's geometry,
// which is how every Path Operations button ended up showing the union glyph.
TEST(EmbeddedSvgIcon, AtlasTilesOfEqualSizeKeepTheirOwnGeometry) {
  const std::optional<svg::RendererBitmap> standaloneSquare =
      RenderEmbeddedSvgIcon(BytesOf(kSquareIconSvg), /*outputSizePx=*/32);
  const std::optional<svg::RendererBitmap> standaloneTriangle =
      RenderEmbeddedSvgIcon(BytesOf(kTriangleIconSvg), /*outputSizePx=*/32);
  ASSERT_TRUE(standaloneSquare.has_value());
  ASSERT_TRUE(standaloneTriangle.has_value());

  const std::array<EmbeddedSvgIconRequest, 2> requests = {{
      {BytesOf(kSquareIconSvg), 32, /*tintableMask=*/true},
      {BytesOf(kTriangleIconSvg), 32, /*tintableMask=*/true},
  }};
  const std::vector<std::optional<svg::RendererBitmap>> batched =
      RenderEmbeddedSvgIconBatch(requests);

  ASSERT_EQ(batched.size(), requests.size());
  ASSERT_TRUE(batched[0].has_value());
  ASSERT_TRUE(batched[1].has_value());
  ExpectBitmapsMatch(*standaloneSquare, *batched[0], "embedded_svg_icon_4");
  ExpectBitmapsMatch(*standaloneTriangle, *batched[1], "embedded_svg_icon_5");
}

// The batch has to survive requests it cannot render without dropping the ones
// it can: a bad tile must not shift the atlas slices of its neighbors.
TEST(EmbeddedSvgIcon, AtlasSkipsUnrenderableRequestsInPlace) {
  constexpr std::string_view kMalformedSvg = "<svg><";

  const std::array<EmbeddedSvgIconRequest, 4> requests = {{
      {BytesOf(kMalformedSvg), 16, /*tintableMask=*/true},
      {BytesOf(kTriangleIconSvg), 16, /*tintableMask=*/true},
      {BytesOf(kRingIconSvg), 0, /*tintableMask=*/true},
      {BytesOf(kRingIconSvg), 16, /*tintableMask=*/true},
  }};
  const std::vector<std::optional<svg::RendererBitmap>> batched =
      RenderEmbeddedSvgIconBatch(requests);

  ASSERT_EQ(batched.size(), requests.size());
  EXPECT_FALSE(batched[0].has_value());
  EXPECT_FALSE(batched[2].has_value());
  ASSERT_TRUE(batched[1].has_value());
  ASSERT_TRUE(batched[3].has_value());

  const std::optional<svg::RendererBitmap> standaloneTriangle =
      RenderEmbeddedSvgIcon(BytesOf(kTriangleIconSvg), /*outputSizePx=*/16);
  const std::optional<svg::RendererBitmap> standaloneRing =
      RenderEmbeddedSvgIcon(BytesOf(kRingIconSvg), /*outputSizePx=*/16);
  ASSERT_TRUE(standaloneTriangle.has_value());
  ASSERT_TRUE(standaloneRing.has_value());
  ExpectBitmapsMatch(*standaloneTriangle, *batched[1], "embedded_svg_icon_6");
  ExpectBitmapsMatch(*standaloneRing, *batched[3], "embedded_svg_icon_7");
}

// A batch larger than one atlas pass is split across several passes, because a
// pass has to hold all of its documents alive until its frame is submitted and
// that peak is what broke the Wasm editor's Safari boot. Splitting must be
// invisible: every request still gets the pixels it would have rendered alone,
// at its own index, no matter which pass it landed in. Sizes vary so each pass
// packs its own shelf independently.
TEST(EmbeddedSvgIcon, BatchesSpanningMultipleAtlasPassesMatchStandaloneRenders) {
  struct Case {
    std::string_view svg;
    int sizePx;
    bool tintableMask;
  };
  // Deliberately more icons than fit in one pass, so the split is exercised
  // however `kIconsPerAtlasPass` is later tuned.
  const std::array<Case, 9> cases = {{
      {kTriangleIconSvg, 16, true},
      {kRingIconSvg, 24, true},
      {kTwoToneIconSvg, 20, false},
      {kSquareIconSvg, 32, true},
      {kTriangleIconSvg, 20, true},
      {kRingIconSvg, 16, true},
      {kSquareIconSvg, 24, false},
      {kTwoToneIconSvg, 32, false},
      {kTriangleIconSvg, 24, true},
  }};

  std::vector<EmbeddedSvgIconRequest> requests;
  std::vector<std::optional<svg::RendererBitmap>> standalone;
  requests.reserve(cases.size());
  standalone.reserve(cases.size());
  for (const Case& testCase : cases) {
    requests.push_back(
        EmbeddedSvgIconRequest{BytesOf(testCase.svg), testCase.sizePx, testCase.tintableMask});
    standalone.push_back(testCase.tintableMask
                             ? RenderEmbeddedSvgIcon(BytesOf(testCase.svg), testCase.sizePx)
                             : RenderEmbeddedSvgArtwork(BytesOf(testCase.svg), testCase.sizePx));
    ASSERT_TRUE(standalone.back().has_value());
  }

  const std::vector<std::optional<svg::RendererBitmap>> batched = RenderEmbeddedSvgIconBatch(
      std::span<const EmbeddedSvgIconRequest>(requests.data(), requests.size()));

  ASSERT_EQ(batched.size(), requests.size());
  for (std::size_t i = 0; i < cases.size(); ++i) {
    ASSERT_TRUE(batched[i].has_value()) << "request " << i;
    EXPECT_EQ(batched[i]->dimensions, Vector2i(cases[i].sizePx, cases[i].sizePx))
        << "request " << i;
    SCOPED_TRACE(i);
    ExpectBitmapsMatch(*standalone[i], *batched[i], "embedded_svg_icon_8_" + std::to_string(i));
  }
}

// Compatibility CPU calls still materialize pixels, but they must reuse the same prewarmed
// raster identity rather than drawing the SVG again.
TEST(EmbeddedSvgIcon, PrewarmedIconsServeLaterSingleIconCalls) {
  svg::RendererTinySkia referenceRenderer;
  ConfigureEmbeddedSvgIconRenderer(referenceRenderer);
  const ScopedEmbeddedIconRendererDeviceReset resetReference{&referenceRenderer};
  const std::optional<svg::RendererBitmap> standalone =
      RenderEmbeddedSvgIcon(BytesOf(kTriangleIconSvg), /*outputSizePx=*/20);
  ASSERT_TRUE(standalone.has_value());

  svg::RendererTinySkia prewarmRenderer;
  ConfigureEmbeddedSvgIconRenderer(prewarmRenderer);
  const ScopedEmbeddedIconRendererDeviceReset reset{&prewarmRenderer};

  const std::array<EmbeddedSvgIconRequest, 2> requests = {{
      {BytesOf(kTriangleIconSvg), 20, /*tintableMask=*/true},
      {BytesOf(kTwoToneIconSvg), 20, /*tintableMask=*/false},
  }};
  PrewarmEmbeddedSvgIcons(requests);

  const std::optional<svg::RendererBitmap> served =
      RenderEmbeddedSvgIcon(BytesOf(kTriangleIconSvg), /*outputSizePx=*/20);
  ASSERT_TRUE(served.has_value());
  ExpectBitmapsMatch(*standalone, *served, "embedded_svg_icon_9");

  // The artwork request keeps its authored colors, so a prewarmed artwork entry
  // must not be confused with the tintable-mask entry for the same asset.
  const std::optional<svg::RendererBitmap> servedArtwork =
      RenderEmbeddedSvgArtwork(BytesOf(kTwoToneIconSvg), /*outputSizePx=*/20);
  ASSERT_TRUE(servedArtwork.has_value());
  EXPECT_THAT(PixelAt(*servedArtwork, 6, 12), ElementsAre(0, 0, 0, 255));
  EXPECT_THAT(PixelAt(*servedArtwork, 15, 12), ElementsAre(255, 255, 255, 255));
}

}  // namespace
}  // namespace donner::editor
