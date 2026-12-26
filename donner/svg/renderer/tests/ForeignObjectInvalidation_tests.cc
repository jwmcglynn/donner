/// @file
/// Binding a frame to a `<foreignObject>` changes only the pixels its render instance draws, so
/// whole-frame rendering must redraw it without reparsing, restyling, laying out or rebuilding the
/// render tree. Each case counts that work across a sequence of bindings on a document with other
/// content, rendered through the whole-frame `Renderer`.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string_view>
#include <tuple>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/style/StyleCascadeMetrics.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::svg {
namespace {

using testing::Eq;
using testing::Gt;
using testing::IsFalse;
using testing::IsTrue;

/// Content around the bound element that each kind of preparation work would touch: styled and
/// transformed shapes, a gradient, a filter, a `<use>`, a nested viewport and sized elements.
constexpr std::string_view kDocument = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
    <style>.shape { fill: #3070c0 } rect:nth-child(odd) { stroke: black }</style>
    <defs>
      <linearGradient id="g"><stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient>
      <filter id="blur"><feGaussianBlur stdDeviation="1"/></filter>
      <circle id="dot" r="3" fill="url(#g)"/>
    </defs>
    <rect class="shape" x="2" y="2" width="20" height="10" transform="rotate(5)"/>
    <ellipse cx="40" cy="10" rx="8" ry="4" filter="url(#blur)" fill="green"/>
    <use href="#dot" x="50" y="50"/>
    <svg x="30" y="30" width="20" height="20" viewBox="0 0 10 10"><rect width="5" height="5"/></svg>
    <foreignObject id="fo" x="8" y="20" width="16" height="12" opacity="0.8">
      <p xmlns="http://www.w3.org/1999/xhtml">Host content</p>
    </foreignObject>
    <use href="#fo" x="30"/>
  </svg>)svg";

/// Counts every computed layout or transform component the layout system creates or replaces in
/// one registry while it is alive.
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

  /// Components created or replaced so far.
  std::size_t count() const { return registry_.ctx().get<Count>().value; }

private:
  /// The count, kept in the registry context where the static signal handler can reach it.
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

/// All preparation work counters for one document.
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
              << ", rootEntity=" << static_cast<std::uint32_t>(work.rootEntity)
              << ", elementsCascaded=" << work.elementsCascaded
              << ", layoutComponents=" << work.layoutComponents
              << ", fullRebuilds=" << work.fullRebuilds
              << ", retainedUpdates=" << work.retainedUpdates
              << ", instanceRebuilds=" << work.instanceRebuilds << "}";
  }
};

/// Matches work equal to \p expected, naming each counter that differs.
testing::Matcher<const PreparationWork&> SameWork(const PreparationWork& expected) {
  using testing::Field;
  return testing::AllOf(
      Field("sourceVersion", &PreparationWork::sourceVersion, Eq(expected.sourceVersion)),
      Field("rootEntity", &PreparationWork::rootEntity, Eq(expected.rootEntity)),
      Field("elementsCascaded", &PreparationWork::elementsCascaded, Eq(expected.elementsCascaded)),
      Field("layoutComponents", &PreparationWork::layoutComponents, Eq(expected.layoutComponents)),
      Field("fullRebuilds", &PreparationWork::fullRebuilds, Eq(expected.fullRebuilds)),
      Field("retainedUpdates", &PreparationWork::retainedUpdates, Eq(expected.retainedUpdates)),
      Field("instanceRebuilds", &PreparationWork::instanceRebuilds, Eq(expected.instanceRebuilds)));
}

/// Snapshot the work counters of \p document.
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

/// A 4x3 opaque frame filled with \p value.
RendererBitmap Frame(std::uint8_t value) {
  RendererBitmap frame;
  frame.dimensions = Vector2i(4, 3);
  frame.rowBytes = 16;
  frame.alphaType = AlphaType::Unpremultiplied;
  frame.pixels.assign(48, value);
  for (std::size_t alpha = 3; alpha < frame.pixels.size(); alpha += 4) {
    frame.pixels[alpha] = 255;
  }
  return frame;
}

class ForeignObjectInvalidationTest : public testing::Test {
protected:
  void SetUp() override {
    ParseWarningSink warnings;
    auto parsed = parser::SVGParser::ParseSVG(kDocument, warnings);
    ASSERT_THAT(parsed.hasError(), IsFalse()) << parsed.error();
    document_.emplace(std::move(parsed.result()));
    element_.emplace(document_->querySelector("#fo")->cast<SVGForeignObjectElement>());
    // The first frame builds everything; the cases count only the work after it.
    renderer_.draw(*document_);
    layout_.emplace(document_->registry());
  }

  void TearDown() override { layout_.reset(); }

  std::optional<SVGDocument> document_;
  std::optional<SVGForeignObjectElement> element_;
  std::optional<LayoutWork> layout_;
  Renderer renderer_;
};

TEST_F(ForeignObjectInvalidationTest, BindingsDoNoPreparationWork) {
  const PreparationWork before = CaptureWork(*document_, *layout_);
  ASSERT_THAT(before.elementsCascaded, Gt(0u)) << "the first frame must have counted its styles";

  constexpr int kBindings = 6;
  for (int i = 0; i < kBindings; ++i) {
    SCOPED_TRACE(i);
    if (i == kBindings - 1) {
      element_->clearRenderTarget();
    } else {
      ASSERT_THAT(
          element_->setRenderTarget(RendererImage(Frame(static_cast<std::uint8_t>(40 * i)))),
          IsTrue());
    }
    EXPECT_THAT(document_->hasPendingRenderInvalidation(), IsTrue())
        << "a binding must make the next frame draw";
    const auto* dirty = document_->registry().try_get<components::DirtyFlagsComponent>(
        element_->entityHandle().entity());
    ASSERT_THAT(dirty, testing::NotNull());
    EXPECT_THAT(dirty->flags, Eq(components::DirtyFlagsComponent::ContentFrame))
        << "a binding marks nothing but the content-frame flag";

    renderer_.draw(*document_);
    EXPECT_THAT(document_->hasPendingRenderInvalidation(), IsFalse());
    EXPECT_THAT(CaptureWork(*document_, *layout_), SameWork(before))
        << "no reparse, style pass, layout or render-tree rebuild";
  }
  EXPECT_THAT(document_->registry()
                  .ctx()
                  .get<components::RenderTreeState>()
                  .counters.contentFrameOnlyPrepares,
              Eq(static_cast<std::uint64_t>(kBindings)));
}

TEST_F(ForeignObjectInvalidationTest, BindingsBetweenFramesCoalesce) {
  const PreparationWork before = CaptureWork(*document_, *layout_);
  for (int i = 0; i < 5; ++i) {
    ASSERT_THAT(element_->setRenderTarget(RendererImage(Frame(static_cast<std::uint8_t>(i)))),
                IsTrue());
  }
  renderer_.draw(*document_);
  EXPECT_THAT(CaptureWork(*document_, *layout_), SameWork(before));
  EXPECT_THAT(document_->registry().view<components::DirtyFlagsComponent>().empty(), IsTrue());
}

TEST_F(ForeignObjectInvalidationTest, BindingAlongsideAnEditAddsNoWork) {
  // The same edit costs the same preparation work with and without a binding in its frame.
  std::optional<SVGElement> rect = document_->querySelector("rect.shape");
  ASSERT_THAT(rect.has_value(), IsTrue());
  const auto workOf = [&](std::string_view fill, bool bind) {
    const PreparationWork before = CaptureWork(*document_, *layout_);
    if (bind) {
      EXPECT_THAT(element_->setRenderTarget(RendererImage(Frame(10))), IsTrue());
    }
    rect->setStyle(fill);
    renderer_.draw(*document_);
    const PreparationWork after = CaptureWork(*document_, *layout_);
    return PreparationWork{
        .sourceVersion = after.sourceVersion - before.sourceVersion,
        .rootEntity = after.rootEntity,
        .elementsCascaded = after.elementsCascaded - before.elementsCascaded,
        .layoutComponents = after.layoutComponents - before.layoutComponents,
        .fullRebuilds = after.fullRebuilds - before.fullRebuilds,
        .retainedUpdates = after.retainedUpdates - before.retainedUpdates,
        .instanceRebuilds = after.instanceRebuilds - before.instanceRebuilds,
    };
  };
  const PreparationWork editAlone = workOf("fill: orange", false);
  ASSERT_THAT(editAlone.fullRebuilds + editAlone.retainedUpdates, Eq(1u))
      << "the edit must prepare the render tree once";
  EXPECT_THAT(workOf("fill: purple", true), SameWork(editAlone));
  EXPECT_THAT(document_->registry().view<components::DirtyFlagsComponent>().empty(), IsTrue());
}

TEST_F(ForeignObjectInvalidationTest, StructuralEditsMarkNoContentFrame) {
  // An edit that may change every input marks all input flags. It must not mark a content frame:
  // only drawing consumes that mark, so a stray one would outlive the preparation that handles the
  // edit.
  SVGRectElement rect = SVGRectElement::Create(*document_);
  document_->svgElement().appendChild(rect);
  const auto dirtyView = document_->registry().view<const components::DirtyFlagsComponent>();
  ASSERT_THAT(dirtyView.begin(), testing::Ne(dirtyView.end()));
  for (const Entity entity : dirtyView) {
    EXPECT_THAT(dirtyView.get<const components::DirtyFlagsComponent>(entity).test(
                    components::DirtyFlagsComponent::ContentFrame),
                IsFalse());
  }
}

TEST_F(ForeignObjectInvalidationTest, FirstDrawConsumesTheBinding) {
  // Single consumer: the first drawing preparation after a binding consumes its mark, whichever
  // renderer draws. A compositor drawing afterwards does not see the binding.
  ASSERT_THAT(element_->setRenderTarget(RendererImage(Frame(10))), IsTrue());
  Renderer screenshot;
  screenshot.draw(*document_);
  EXPECT_THAT(document_->hasPendingRenderInvalidation(), IsFalse());
  EXPECT_THAT(document_->registry().view<components::DirtyFlagsComponent>().empty(), IsTrue());
}

TEST(ForeignObjectQueryWorkTest, HitTestsBetweenBindingAndDrawDoNoWork) {
  // The frame is drawn through pattern content, so the draw after a binding restyles nothing but
  // redraws the painted shape. Hit tests before that draw must not do that work, however many.
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
        <defs><pattern id="p" patternUnits="userSpaceOnUse" width="16" height="16">
          <foreignObject id="fo" width="8" height="8"/></pattern></defs>
        <rect id="painted" width="32" height="32" fill="url(#p)"/>
        <rect x="40" y="40" width="8" height="8" fill="green"/>
      </svg>)svg",
      warnings);
  ASSERT_THAT(parsed.hasError(), IsFalse());
  SVGDocument document = std::move(parsed.result());
  SVGForeignObjectElement element = document.querySelector("#fo")->cast<SVGForeignObjectElement>();
  Renderer renderer;
  renderer.draw(document);
  LayoutWork layout(document.registry());

  ASSERT_THAT(element.setRenderTarget(RendererImage(Frame(10))), IsTrue());
  const PreparationWork before = CaptureWork(document, layout);
  DonnerController hitTester(document);
  for (int i = 0; i < 5; ++i) {
    SCOPED_TRACE(i);
    std::ignore = hitTester.findIntersecting(Vector2d(10, 10));
    EXPECT_THAT(CaptureWork(document, layout), SameWork(before));
    EXPECT_THAT(document.hasPendingRenderInvalidation(), IsTrue());
  }

  renderer.draw(document);
  EXPECT_THAT(document.hasPendingRenderInvalidation(), IsFalse());
  const PreparationWork after = CaptureWork(document, layout);
  EXPECT_THAT(after.fullRebuilds + after.retainedUpdates,
              Eq(before.fullRebuilds + before.retainedUpdates + 1))
      << "the draw prepares once to redraw the shape that paints the pattern";
}

}  // namespace
}  // namespace donner::svg
