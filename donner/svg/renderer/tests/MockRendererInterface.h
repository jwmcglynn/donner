#pragma once
/// @file
///
/// Shared GMock fixture for `RendererInterface`. Every mock method is a
/// straight `MOCK_METHOD(...)` with the same signature as the interface;
/// nothing test-specific lives here. Compositor-oriented tests used to keep
/// five identical copies of this class in five files - see PR #531 review.

#include <gmock/gmock.h>

#include "donner/svg/renderer/RendererInterface.h"

namespace donner::svg::tests {

class MockRendererInterface : public RendererInterface {
public:
  MOCK_METHOD(void, draw, (SVGDocument & document), (override));
  MOCK_METHOD(void, draw, (SVGDocument & document, ParseWarningSink& warningSink), (override));
  MOCK_METHOD(int, width, (), (const, override));
  MOCK_METHOD(int, height, (), (const, override));
  MOCK_METHOD(void, beginFrame, (const RenderViewport& viewport), (override));
  MOCK_METHOD(void, endFrame, (), (override));
  MOCK_METHOD(void, setTransform, (const Transform2d& transform), (override));
  MOCK_METHOD(void, pushTransform, (const Transform2d& transform), (override));
  MOCK_METHOD(void, popTransform, (), (override));
  MOCK_METHOD(void, pushClip, (const ResolvedClip& clip), (override));
  MOCK_METHOD(void, popClip, (), (override));
  MOCK_METHOD(void, pushIsolatedLayer, (double opacity, MixBlendMode blendMode), (override));
  MOCK_METHOD(void, popIsolatedLayer, (), (override));
  MOCK_METHOD(void, pushFilterLayer,
              (const components::FilterGraph& filterGraph,
               const std::optional<Box2d>& filterRegion),
              (override));
  MOCK_METHOD(void, popFilterLayer, (), (override));
  MOCK_METHOD(void, pushMask, (const std::optional<Box2d>& maskBounds), (override));
  MOCK_METHOD(void, pushMask, (const std::optional<Box2d>& maskBounds, MaskType maskType),
              (override));
  MOCK_METHOD(void, pushMask,
              (const std::optional<Box2d>& maskBounds, MaskType maskType,
               ColorInterpolation colorInterpolation),
              (override));
  MOCK_METHOD(void, transitionMaskToContent, (), (override));
  MOCK_METHOD(void, popMask, (), (override));
  MOCK_METHOD(void, pushMaskCompositeLayer, (MaskCompositeMode mode), (override));
  MOCK_METHOD(void, popMaskCompositeLayer, (), (override));
  MOCK_METHOD(bool, beginPatternTile, (const Box2d& tileRect, const Transform2d& targetFromPattern),
              (override));
  MOCK_METHOD(bool, beginPatternWindow,
              (const Box2d& windowRect, const Transform2d& targetFromWindow,
               const Vector2i& rasterSize),
              (override));
  MOCK_METHOD(void, endPatternTile, (bool forStroke, std::optional<std::uint64_t> spanSlot),
              (override));
  MOCK_METHOD(void, setPaint, (const PaintParams& paint), (override));
  MOCK_METHOD(void, drawPath, (const PathShape& path, const StrokeParams& stroke), (override));
  MOCK_METHOD(void, drawRect, (const Box2d& rect, const StrokeParams& stroke), (override));
  MOCK_METHOD(void, drawEllipse, (const Box2d& bounds, const StrokeParams& stroke), (override));
  MOCK_METHOD(void, drawImage, (const ImageResource& image, const ImageParams& params), (override));
  MOCK_METHOD(bool, drawTextureSnapshot,
              (const RendererTextureSnapshot& texture, const Box2d& targetRect, double opacity,
               bool pixelated),
              (override));
  MOCK_METHOD(void, drawText,
              (Registry & registry, const components::ComputedTextComponent& text,
               const TextParams& params),
              (override));
  MOCK_METHOD(RendererBitmap, takeSnapshot, (), (const, override));
  MOCK_METHOD(RendererBitmap, takeSnapshotInterruptibly,
              (const std::function<bool()>& shouldCancel), (const, override));
  MOCK_METHOD(std::shared_ptr<const RendererTextureSnapshot>, takeTextureSnapshot, (), (override));
  MOCK_METHOD(bool, requiresTextureSnapshotPresentation, (), (const, override));
  MOCK_METHOD(RendererFilterPreparationBudget*, filterPreparationBudget, (), (override));
  MOCK_METHOD(RendererCssMaskRasterWorkBudget*, cssMaskRasterWorkBudget, (), (override));
  MOCK_METHOD(std::unique_ptr<RendererInterface>, createOffscreenInstance, (), (const, override));
  MOCK_METHOD(void, setDebugGeometryOverlay, (bool enabled), (override));
  MOCK_METHOD(bool, debugGeometryOverlay, (), (const, override));

  /// 1×1 opaque-black RGBA bitmap. Cheap way to satisfy cache-warming code
  /// paths that read `takeSnapshot()` and expect a non-empty bitmap.
  static RendererBitmap makeDummyBitmap() {
    RendererBitmap bitmap;
    bitmap.dimensions = Vector2i(1, 1);
    bitmap.rowBytes = 4;
    bitmap.pixels = {0, 0, 0, 255};
    return bitmap;
  }
};

}  // namespace donner::svg::tests
