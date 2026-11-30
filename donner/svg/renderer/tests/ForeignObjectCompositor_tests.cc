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
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/compositor/CompositorController.h"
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
 * B, composites again, and compares each composited frame with a full render of the document.
 *
 * @param body Document content.
 * @param promoted Ids of the elements to promote to their own layers.
 * @param label Comparison label.
 */
void ExpectNewFrameComposited(std::string_view body, std::initializer_list<std::string_view> promoted,
                              std::string_view label) {
  std::optional<SVGDocument> document = Parse(body);
  ASSERT_THAT(document.has_value(), IsTrue());
  SVGForeignObjectElement element =
      document->querySelector("#fo")->cast<SVGForeignObjectElement>();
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
  ExpectNewFrameComposited(std::string(kElement) + std::string(kDivider) +
                               "<use id='copy' href='#fo' x='20'/>",
                           {"divider"}, "foreign_object_compositor_use_segment");
}

TEST(ForeignObjectCompositorTests, UseCopyInItsOwnLayer) {
  ExpectNewFrameComposited(std::string(kElement) + std::string(kDivider) +
                               "<use id='copy' href='#fo' x='20'/>",
                           {"copy"}, "foreign_object_compositor_use_layer");
}

TEST(ForeignObjectCompositorTests, ElementOnlyInDefs) {
  ExpectNewFrameComposited("<defs>" + std::string(kElement) + "</defs>" + std::string(kDivider) +
                               "<use id='copy' href='#fo' x='20'/>",
                           {"divider"}, "foreign_object_compositor_defs");
}

TEST(ForeignObjectCompositorTests, PatternContent) {
  ExpectNewFrameComposited("<defs><pattern id='p' patternUnits='userSpaceOnUse' width='8' "
                           "height='8'>" +
                               std::string(kElement) +
                               "</pattern></defs>" + std::string(kDivider) +
                               "<rect id='painted' x='18' y='2' width='12' height='12' "
                               "fill='url(#p)'/>",
                           {"divider"}, "foreign_object_compositor_pattern");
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
void ExpectEditSurvivesHitTest(std::string_view body,
                               const std::function<void(SVGDocument&)>& edit,
                               bool expectStillPending, std::string_view label) {
  std::optional<SVGDocument> document = Parse(body);
  ASSERT_THAT(document.has_value(), IsTrue());
  ASSERT_THAT(
      document->querySelector("#fo")->cast<SVGForeignObjectElement>().setRenderTarget(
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
        ASSERT_THAT(
            document.querySelector("#fo")->cast<SVGForeignObjectElement>().setRenderTarget(
                Frame(40, 200)),
            IsTrue());
      },
      /*expectStillPending=*/true, "compositor_binding_hit_test");
}

}  // namespace
}  // namespace donner::svg
