/// @file
/// Host frames bound to a `<foreignObject>` are trusted input, but they still have to be well
/// formed and fit the document's memory cap, and the document's geometry must not turn a bound
/// frame into a larger allocation than the same geometry costs any other element. Invalid or
/// refused frames leave the previous binding in place.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/resources/RenderTargetComponent.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/resources/ImageResource.h"

namespace donner::svg {
namespace {

using components::DocumentResourceFamilyBudget;
using components::RenderTargetCounters;
using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;
using testing::Eq;
using testing::IsFalse;
using testing::IsTrue;

/// Parses \p body in a 16x16 document, charging decoded pixels to \p family when given.
std::optional<SVGDocument> Parse(std::string_view body,
                                 std::shared_ptr<DocumentResourceFamilyBudget> family = nullptr) {
  const std::string source = "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>" +
                             std::string(body) + "</svg>";
  SVGDocument::Settings settings;
  settings.resourceFamilyBudget = std::move(family);
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  if (parsed.hasError()) {
    ADD_FAILURE() << "Parse error: " << parsed.error();
    return std::nullopt;
  }
  return std::move(parsed.result());
}

/// A tightly packed opaque straight-alpha frame of \p size filled with \p value.
RendererBitmap Frame(Vector2i size, std::uint8_t value = 0x80) {
  RendererBitmap frame;
  frame.dimensions = size;
  frame.rowBytes = static_cast<std::size_t>(size.x) * 4u;
  frame.alphaType = AlphaType::Unpremultiplied;
  frame.pixels.assign(frame.rowBytes * static_cast<std::size_t>(size.y), value);
  for (std::size_t alpha = 3; alpha < frame.pixels.size(); alpha += 4) {
    frame.pixels[alpha] = 255;
  }
  return frame;
}

constexpr std::string_view kElement = "<foreignObject id='fo' width='16' height='16'/>";

/// Bytes one bound frame of \p size retains.
std::size_t FrameBytes(Vector2i size) {
  return static_cast<std::size_t>(size.x) * static_cast<std::size_t>(size.y) * 4u;
}

class ForeignObjectResourceLimitTest : public testing::Test {
protected:
  /// Parses \p body with a family that allows \p decodedImageBytes of decoded pixels.
  void Load(std::string_view body, std::size_t decodedImageBytes) {
    DocumentResourceFamilyBudget::Limits limits;
    limits.decodedImageBytes = decodedImageBytes;
    family_ = std::make_shared<DocumentResourceFamilyBudget>(limits);
    document_ = Parse(body, family_);
    ASSERT_THAT(document_.has_value(), IsTrue());
    element_.emplace(document_->querySelector("#fo")->cast<SVGForeignObjectElement>());
  }

  std::size_t retainedFrameBytes() const {
    return family_->retainedBytes(DocumentResourceFamilyBudget::Kind::DecodedImage);
  }

  const RenderTargetCounters& counters() {
    return document_->registry().ctx().get<RenderTargetCounters>();
  }

  /// The rendered document.
  RendererBitmap render() {
    Renderer renderer;
    renderer.draw(*document_);
    return renderer.takeSnapshot();
  }

  std::shared_ptr<DocumentResourceFamilyBudget> family_;
  std::optional<SVGDocument> document_;
  std::optional<SVGForeignObjectElement> element_;
};

TEST_F(ForeignObjectResourceLimitTest, InvalidFramesAreRefusedAndKeepThePreviousFrame) {
  Load(kElement, 64u * 1024 * 1024);
  ASSERT_THAT(element_->setRenderTarget(RendererImage(Frame(Vector2i(16, 16), 0x40))), IsTrue());
  const RendererBitmap bound = render();

  struct InvalidFrame {
    std::string_view name;
    RendererBitmap frame;
  };
  RendererBitmap shortRows = Frame(Vector2i(4, 4));
  shortRows.rowBytes = 12;
  RendererBitmap shortBuffer = Frame(Vector2i(4, 4));
  shortBuffer.pixels.resize(shortBuffer.pixels.size() - 1);
  RendererBitmap strideOverflow = Frame(Vector2i(4, 4));
  strideOverflow.rowBytes = SIZE_MAX / 2;
  InvalidFrame invalid[] = {
      {"too wide", Frame(Vector2i(kMaxImageDimension + 1, 1))},
      {"too tall", Frame(Vector2i(1, kMaxImageDimension + 1))},
      {"stride shorter than a row", std::move(shortRows)},
      {"buffer shorter than its rows", std::move(shortBuffer)},
      {"stride past the buffer", std::move(strideOverflow)},
  };
  std::uint64_t refused = 0;
  for (InvalidFrame& frame : invalid) {
    SCOPED_TRACE(frame.name);
    EXPECT_THAT(element_->setRenderTarget(RendererImage(std::move(frame.frame))), IsFalse());
    EXPECT_THAT(counters().invalidFrames, Eq(++refused));
    EXPECT_THAT(element_->hasRenderTarget(), IsTrue());
    EXPECT_THAT(retainedFrameBytes(), Eq(FrameBytes(Vector2i(16, 16))));
    CompareBitmapToBitmap(render(), bound, "foreign_object_invalid_frame_keeps_previous",
                          PixelmatchIdentityParams());
  }
}

TEST_F(ForeignObjectResourceLimitTest, FramesUpToTheDecodeLimitAreAccepted) {
  Load(kElement, 64u * 1024 * 1024);
  EXPECT_THAT(element_->setRenderTarget(RendererImage(Frame(Vector2i(kMaxImageDimension, 1)))),
              IsTrue());
  EXPECT_THAT(element_->setRenderTarget(RendererImage(Frame(Vector2i(1, kMaxImageDimension)))),
              IsTrue());
  EXPECT_THAT(counters().invalidFrames, Eq(0u));
}

TEST_F(ForeignObjectResourceLimitTest, CpuFramesAreChargedToTheDecodedImageBudget) {
  const Vector2i size(8, 8);
  // Room for two frames: one bound, and its replacement while the swap happens.
  Load(kElement, 2 * FrameBytes(size));
  ASSERT_THAT(element_->setRenderTarget(RendererImage(Frame(size, 0x40))), IsTrue());
  EXPECT_THAT(retainedFrameBytes(), Eq(FrameBytes(size)));
  ASSERT_THAT(element_->setRenderTarget(RendererImage(Frame(size, 0x60))), IsTrue());
  EXPECT_THAT(retainedFrameBytes(), Eq(FrameBytes(size))) << "a replaced frame releases its charge";
  const RendererBitmap bound = render();

  EXPECT_THAT(element_->setRenderTarget(RendererImage(Frame(Vector2i(16, 16)))), IsFalse());
  EXPECT_THAT(counters().budgetRefusals, Eq(1u));
  EXPECT_THAT(element_->hasRenderTarget(), IsTrue());
  EXPECT_THAT(retainedFrameBytes(), Eq(FrameBytes(size)));
  CompareBitmapToBitmap(render(), bound, "foreign_object_refused_frame_keeps_previous",
                        PixelmatchIdentityParams());

  ASSERT_THAT(element_->setRenderTarget(RendererImage(Frame(size, 0x20))), IsTrue())
      << "a refused frame must not stop later frames that fit";
  element_->clearRenderTarget();
  EXPECT_THAT(retainedFrameBytes(), Eq(0u)) << "a cleared frame releases its charge";
}

TEST_F(ForeignObjectResourceLimitTest, ImagesAndFramesShareTheBudget) {
  // A 3x2 decoded image takes 24 bytes of a 40 byte allowance, leaving room for a 2x2 frame but not
  // a 3x2 one.
  Load(
      "<image width='3' height='2' href='data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAMAAAAC"
      "CAYAAACddGYaAAAAI0lEQVR42mP438Dwn2HB/wMaJwIaGE5oLPj//z+DAwMDw38Ari8MarxRuBEAAAAASUVORK5CYII="
      "'/>" +
          std::string(kElement),
      40);
  render();
  ASSERT_THAT(retainedFrameBytes(), Eq(24u)) << "the image must have decoded";
  EXPECT_THAT(element_->setRenderTarget(RendererImage(Frame(Vector2i(3, 2)))), IsFalse());
  EXPECT_THAT(element_->setRenderTarget(RendererImage(Frame(Vector2i(2, 2)))), IsTrue());
  EXPECT_THAT(retainedFrameBytes(), Eq(40u));
}

TEST_F(ForeignObjectResourceLimitTest, GpuFramesAreNotChargedToTheDecodedImageBudget) {
  class Texture : public RendererTextureSnapshot {
  public:
    Vector2i dimensions() const override { return Vector2i(64, 64); }
    AlphaType alphaType() const override { return AlphaType::Premultiplied; }
  };
  Load(kElement, 16);
  EXPECT_THAT(element_->setRenderTarget(RendererImage(std::make_shared<Texture>())), IsTrue());
  EXPECT_THAT(retainedFrameBytes(), Eq(0u));
}

TEST_F(ForeignObjectResourceLimitTest, ExtremeGeometryCostsWhatARectCosts) {
  // Huge geometry with an isolated layer and a filter: the bound frame must reach the same surfaces
  // as a `rect` of the same geometry, since Donner never sizes a buffer by the element's geometry.
  constexpr std::string_view kEffects =
      "<filter id='f'><feGaussianBlur stdDeviation='2'/></filter>";
  constexpr std::string_view kGeometry =
      " x='-5000000' y='-5000000' width='10000000' height='10000000' opacity='0.5' "
      "filter='url(#f)'";
  Load(std::string(kEffects) + "<foreignObject id='fo'" + std::string(kGeometry) + "/>",
       64u * 1024 * 1024);
  ASSERT_THAT(element_->setRenderTarget(RendererImage(Frame(Vector2i(64, 64)))), IsTrue());
  Renderer frameRenderer;
  frameRenderer.draw(*document_);
  const RendererResourceStats frameStats = frameRenderer.resourceStats();

  std::optional<SVGDocument> rect =
      Parse(std::string(kEffects) + "<rect fill='gray'" + std::string(kGeometry) + "/>");
  ASSERT_THAT(rect.has_value(), IsTrue());
  Renderer rectRenderer;
  rectRenderer.draw(*rect);
  const RendererResourceStats rectStats = rectRenderer.resourceStats();

  EXPECT_THAT(frameStats.surfaceCount, Eq(rectStats.surfaceCount));
  EXPECT_THAT(frameStats.surfaceBytes, Eq(rectStats.surfaceBytes));
  EXPECT_THAT(frameStats.surfacePeakBytes, Eq(rectStats.surfacePeakBytes));
  EXPECT_THAT(frameStats.surfaceBudgetRejected, Eq(rectStats.surfaceBudgetRejected));
  EXPECT_THAT(frameStats.filterExecutions, Eq(rectStats.filterExecutions));
  EXPECT_THAT(frameStats.filterBudgetRejected, Eq(rectStats.filterBudgetRejected));
}

}  // namespace
}  // namespace donner::svg
