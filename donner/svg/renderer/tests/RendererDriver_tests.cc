#include "donner/svg/renderer/RendererDriver.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/xml/components/TreeComponent.h"
#include "donner/css/Specificity.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/components/ComputedClipPathsComponent.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/filter/ComputedFilterResourceBudget.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/filter/FilterGraph.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/renderer/SubDocumentWarnings.h"
#include "donner/svg/renderer/tests/MockRendererInterface.h"
#include "donner/svg/tests/ParserTestUtils.h"
#include "donner/svg/text/TextEngine.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"

using ::testing::_;
using ::testing::AllOf;
using ::testing::AtLeast;
using ::testing::Eq;
using ::testing::Field;
using ::testing::SizeIs;

namespace donner::svg {

struct RendererFilterPreparationBudgetTestAccess {
  static void store(RendererFilterPreparationBudget& budget,
                    const renderer_detail::RendererFilterImageCacheKey& key,
                    renderer_detail::RendererFilterPreparedImage image) {
    budget.storeCachedImage(key, std::move(image), 4);
  }

  static bool contains(RendererFilterPreparationBudget& budget,
                       const renderer_detail::RendererFilterImageCacheKey& key) {
    return budget.findCachedImage(key).has_value();
  }
};

namespace {

MATCHER_P(Vector2dEq, expected, "matches Vector2d") {
  return arg.x == expected.x && arg.y == expected.y;
}

MATCHER(IsIdentityTransform, "identity transform") {
  const Transform2d identity;
  for (size_t i = 0; i < 6; ++i) {
    if (std::abs(arg.data[i] - identity.data[i]) > 1e-9) {
      return false;
    }
  }
  return true;
}

MATCHER_P(PathCommandsAre, expected, "path commands match") {
  const auto commands = arg.pathOrEmpty().commands();
  if (commands.size() != expected.size()) {
    return false;
  }
  for (size_t i = 0; i < expected.size(); ++i) {
    if (commands[i].verb != expected[i]) {
      return false;
    }
  }
  return arg.fillRule == FillRule::NonZero;
}

MATCHER_P(ClipHasPaths, count, "clip has expected path count") {
  const bool hasExpectedCount = arg.clipPaths.size() == count;
  const bool hasNoMask = !arg.mask.has_value();
  const bool hasNoRect = !arg.clipRect.has_value();
  return hasExpectedCount && hasNoMask && hasNoRect;
}

MATCHER(HasClipRect, "clip contains a rectangle") {
  return arg.clipRect.has_value();
}

MATCHER_P(BoxSizeEq, expected, "box has expected size") {
  return arg.size() == expected;
}

MATCHER_P2(TransformNear, expected, tolerance, "transform near") {
  for (size_t i = 0; i < 6; ++i) {
    if (std::abs(arg.data[i] - expected.data[i]) > tolerance) {
      return false;
    }
  }
  return true;
}

using MockRendererInterface = tests::MockRendererInterface;

class RendererDriverTest : public ::testing::Test {
protected:
  SVGDocument makeDocument(std::string_view svg, Vector2i size = kTestSvgDefaultSize) {
    return instantiateSubtree(svg, parser::SVGParser::Options(), size);
  }

  ::testing::NiceMock<MockRendererInterface> renderer;
  RendererDriver driver{renderer};
};

TEST_F(RendererDriverTest, DrawResolvesStrokeAndDashesAgainstComputedLineHeight) {
  SVGDocument document = makeDocument(R"svg(
    <path d="M0 30H100" style="font-size:10px;line-height:30px;fill:none;stroke:black;
          stroke-width:calc(1lh + 1px);stroke-dasharray:1lh 2px;stroke-dashoffset:0.5lh" />
  )svg");
  EXPECT_CALL(renderer, drawPath(_, _)).WillOnce([](const PathShape&, const StrokeParams& stroke) {
    EXPECT_DOUBLE_EQ(stroke.strokeWidth, 31.0);
    EXPECT_THAT(stroke.dashArray, testing::ElementsAre(30.0, 2.0));
    EXPECT_DOUBLE_EQ(stroke.dashOffset, 15.0);
  });
  driver.draw(document);
}

TEST_F(RendererDriverTest, MiterRangeBoundsIncludeTheTip) {
  auto document = makeDocument(R"svg(
    <path id="stroke" d="M20 36 L32 20 L44 36" fill="none" stroke="green"
          stroke-width="10" stroke-linejoin="miter" stroke-miterlimit="1.7"/>
  )svg",
                               Vector2i(64, 64));
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  const auto element = document.querySelector("#stroke");
  ASSERT_THAT(element, testing::Ne(std::nullopt));
  const Entity entity = element->entityHandle().entity();
  const auto bounds = driver.computeEntityRangeBounds(
      document.registry(), entity, entity, RenderViewport{.size = Vector2d(64, 64)}, Transform2d());
  ASSERT_THAT(bounds, testing::Ne(std::nullopt));
  EXPECT_LE(bounds->topLeft.y, 20.0 - 25.0 / 3.0);
}

// Stroke bounds follow the stroke the renderer resolved, not the specified value: a reference
// to a missing paint server without a fallback paints nothing, so it widens no bounds, while a
// fallback color still strokes.
TEST_F(RendererDriverTest, RangeBoundsFollowTheResolvedStroke) {
  auto document = makeDocument(R"svg(
    <rect id="missing" x="10" y="10" width="20" height="20" fill="green"
          stroke="url(#absent)" stroke-width="8"/>
    <rect id="fallback" x="10" y="10" width="20" height="20" fill="green"
          stroke="url(#absent) blue" stroke-width="8"/>
  )svg",
                               Vector2i(64, 64));
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  const auto boundsOf = [&](const char* selector) {
    const auto element = document.querySelector(selector);
    EXPECT_THAT(element, testing::Ne(std::nullopt));
    const Entity entity = element->entityHandle().entity();
    return driver.computeEntityRangeBounds(document.registry(), entity, entity,
                                           RenderViewport{.size = Vector2d(64, 64)}, Transform2d());
  };
  EXPECT_THAT(boundsOf("#missing"),
              testing::Optional(testing::Eq(Box2d(Vector2d(10, 10), Vector2d(30, 30)))));
  const auto fallback = boundsOf("#fallback");
  ASSERT_THAT(fallback, testing::Ne(std::nullopt));
  EXPECT_LE(fallback->topLeft.x, 6.0);
  EXPECT_GE(fallback->bottomRight.y, 34.0);
}

// A foreignObject paints none of its own content and none of its children, so it adds nothing to
// the painted bounds of a range, which stay those of the shapes around it.
TEST_F(RendererDriverTest, ForeignObjectAddsNoPaintedBounds) {
  auto document = makeDocument(R"svg(
    <g id="group" opacity="0.5">
      <rect x="4" y="4" width="8" height="8" fill="green"/>
      <foreignObject id="foreign" x="40" y="40" width="20" height="20">
        <rect width="64" height="64" fill="red"/>
      </foreignObject>
    </g>
  )svg",
                               Vector2i(64, 64));
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  const auto group = document.querySelector("#group");
  const auto foreign = document.querySelector("#foreign");
  ASSERT_THAT(group, testing::Ne(std::nullopt));
  ASSERT_THAT(foreign, testing::Ne(std::nullopt));
  const auto bounds = driver.computeEntityRangeBounds(
      document.registry(), group->entityHandle().entity(), foreign->entityHandle().entity(),
      RenderViewport{.size = Vector2d(64, 64)}, Transform2d());
  EXPECT_THAT(bounds, testing::Optional(testing::Eq(Box2d(Vector2d(4, 4), Vector2d(12, 12)))));
}

// A foreignObject with a bound frame paints its whole rectangle, under its own transform, so a
// translucent range around it is bounded to include the frame rather than clip it away. The
// children stay out of the bounds.
TEST_F(RendererDriverTest, ForeignObjectWithFrameAddsItsRectangleToPaintedBounds) {
  auto document = makeDocument(R"svg(
    <g id="group" opacity="0.5">
      <rect x="4" y="4" width="8" height="8" fill="green"/>
      <foreignObject id="foreign" x="20" y="30" width="20" height="10"
                     transform="translate(5 2)">
        <rect width="64" height="64" fill="red"/>
      </foreignObject>
    </g>
  )svg",
                               Vector2i(64, 64));
  const auto group = document.querySelector("#group");
  const auto foreign = document.querySelector("#foreign");
  ASSERT_THAT(group, testing::Ne(std::nullopt));
  ASSERT_THAT(foreign, testing::Ne(std::nullopt));
  RendererBitmap frame;
  frame.dimensions = Vector2i(2, 2);
  frame.rowBytes = 8;
  frame.pixels.assign(16, 255);
  ASSERT_THAT(
      foreign->cast<SVGForeignObjectElement>().setRenderTarget(RendererImage(std::move(frame))),
      testing::IsTrue());
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  const auto bounds = driver.computeEntityRangeBounds(
      document.registry(), group->entityHandle().entity(), foreign->entityHandle().entity(),
      RenderViewport{.size = Vector2d(64, 64)}, Transform2d());
  EXPECT_THAT(bounds, testing::Optional(testing::Eq(Box2d(Vector2d(4, 4), Vector2d(45, 42)))));
}

TEST_F(RendererDriverTest, ScaleInvariantRangeBoundsClampsAtRangeEnd) {
  auto document = makeDocument(R"svg(
    <defs>
      <clipPath id="clip">
        <rect x="6" y="6" width="20" height="20"/>
      </clipPath>
      <filter id="blur">
        <feGaussianBlur stdDeviation="2"/>
      </filter>
    </defs>
    <g id="group" clip-path="url(#clip)">
      <rect id="child1" x="4" y="4" width="12" height="12" fill="green"/>
      <rect id="child2" x="10" y="10" width="40" height="40" fill="red" filter="url(#blur)"/>
    </g>
    <g id="hidden" display="none">
      <rect id="hiddenChild" x="0" y="0" width="30" height="30" fill="blue"/>
    </g>
    <rect id="after" x="20" y="20" width="8" height="8" fill="green"/>
  )svg",
                               Vector2i(64, 64));
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);

  const auto entityFor = [&](const char* selector) {
    const auto element = document.querySelector(selector);
    EXPECT_THAT(element, testing::Ne(std::nullopt)) << selector;
    return element->entityHandle().entity();
  };
  const Entity group = entityFor("#group");
  const Entity child1 = entityFor("#child1");
  const Entity child2 = entityFor("#child2");
  const Entity after = entityFor("#after");

  // Single-container range [group, group] must not descend into child1 or child2.
  bool unknown = true;
  EXPECT_THAT(
      RendererDriver::ComputeScaleInvariantRangeBounds(document.registry(), group, group, unknown),
      testing::Eq(std::nullopt));
  EXPECT_THAT(unknown, testing::IsFalse());

  // Partial container range [group, child1] bounds child1 clipped by group without visiting child2.
  unknown = true;
  EXPECT_THAT(
      RendererDriver::ComputeScaleInvariantRangeBounds(document.registry(), group, child1, unknown),
      testing::Optional(testing::Eq(Box2d(Vector2d(6, 6), Vector2d(16, 16)))));
  EXPECT_THAT(unknown, testing::IsFalse());

  // Full container range [group, child2] includes child2's filter and reports unknown.
  unknown = false;
  EXPECT_THAT(
      RendererDriver::ComputeScaleInvariantRangeBounds(document.registry(), group, child2, unknown),
      testing::Eq(std::nullopt));
  EXPECT_THAT(unknown, testing::IsTrue());

  // Range [child1, after] spanning past child2 also sees child2's filter, whereas [after, after]
  // bounds only the trailing sibling.
  unknown = false;
  EXPECT_THAT(
      RendererDriver::ComputeScaleInvariantRangeBounds(document.registry(), child1, after, unknown),
      testing::Eq(std::nullopt));
  EXPECT_THAT(unknown, testing::IsTrue());

  unknown = true;
  EXPECT_THAT(
      RendererDriver::ComputeScaleInvariantRangeBounds(document.registry(), after, after, unknown),
      testing::Optional(testing::Eq(Box2d(Vector2d(20, 20), Vector2d(28, 28)))));
  EXPECT_THAT(unknown, testing::IsFalse());
}

TEST_F(RendererDriverTest, CssPolygonWindingIsIndependentOfElementClipRule) {
  SVGDocument document = makeDocument(R"svg(
    <g clip-rule="evenodd" clip-path="polygon(nonzero, 8px 8px, 56px 8px, 56px 56px,
        8px 56px, 8px 8px, 56px 8px, 56px 56px, 8px 56px) view-box">
      <rect width="64" height="64" fill="red"/>
    </g>
  )svg",
                                      Vector2i(64, 64));
  EXPECT_CALL(renderer, pushClip(_)).WillOnce([](const ResolvedClip& clip) {
    ASSERT_THAT(clip.clipPaths, SizeIs(1));
    EXPECT_THAT(clip.clipPaths.front().fillRule, Eq(FillRule::NonZero));
    EXPECT_THAT(clip.clipPaths.front().path.commands(), testing::Not(testing::IsEmpty()));
  });
  driver.draw(document);
}

TEST_F(RendererDriverTest, BeginsAndEndsFrameAroundTraversal) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="8" height="6" fill="red" />
  )svg");

  RendererBitmap snapshot;
  snapshot.dimensions = Vector2i(16, 16);
  snapshot.rowBytes = snapshot.dimensions.x * 4;
  snapshot.pixels.resize(snapshot.rowBytes * snapshot.dimensions.y, 255);

  const std::array<Path::Verb, 5> rectCommands = {Path::Verb::MoveTo, Path::Verb::LineTo,
                                                  Path::Verb::LineTo, Path::Verb::LineTo,
                                                  Path::Verb::ClosePath};

  const auto viewportSizeMatcher = Field(&RenderViewport::size, Vector2dEq(Vector2d(16, 16)));

  EXPECT_CALL(renderer, beginFrame(viewportSizeMatcher)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(PathCommandsAre(rectCommands), _)).Times(AtLeast(1));

  EXPECT_CALL(renderer, takeSnapshot()).WillOnce(testing::Return(snapshot));

  driver.draw(document);

  const RendererBitmap bitmap = driver.takeSnapshot();
  EXPECT_FALSE(bitmap.empty());
  EXPECT_THAT(bitmap.dimensions, Eq(Vector2i(16, 16)));
}

/// `PathShape` borrows the geometry it draws. Copying it instead would allocate twice per
/// drawable per frame, which is pure waste on a steady frame where nothing changed, so pin
/// the pointer identity: each drawn path must be the spline of the entity that same
/// `PathShape` names in `sourceEntity`.
///
/// Checking correspondence rather than "is one of the live splines" matters, because the
/// weaker check would still pass if the driver handed every draw the same wrong (but live)
/// component. That is exactly the failure mode an erase-during-traversal would produce.
TEST_F(RendererDriverTest, DrawPathBorrowsTheEntitySplineInsteadOfCopyingIt) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="8" height="6" fill="red" />
    <circle cx="4" cy="4" r="2" fill="blue" />
  )svg");

  std::vector<std::pair<Entity, const Path*>> drawnPaths;
  EXPECT_CALL(renderer, drawPath(_, _))
      .WillRepeatedly([&drawnPaths](const PathShape& path, const StrokeParams&) {
        drawnPaths.emplace_back(path.sourceEntity.entity(), path.path);
      });

  driver.draw(document);

  ASSERT_FALSE(drawnPaths.empty());

  Registry& registry = document.registry();
  for (const auto& [sourceEntity, drawn] : drawnPaths) {
    // Compared with `!=` rather than ASSERT_NE: gtest's comparison helper would instantiate
    // its printer over `entt::null_t`, which does not survive template instantiation here.
    ASSERT_TRUE(sourceEntity != entt::null)
        << "the driver should always name the entity a shape draw came from";
    const auto* computedPath = registry.try_get<components::ComputedPathComponent>(sourceEntity);
    ASSERT_NE(computedPath, nullptr)
        << "sourceEntity should still own the ComputedPathComponent the draw was built from";
    EXPECT_EQ(drawn, &computedPath->spline)
        << "drawPath must borrow the source entity's own spline; a different address means "
           "the driver copied the geometry, and a different entity's address means the "
           "borrow was repointed";
  }
}

TEST_F(RendererDriverTest, ConcurrentDomDrawReplaysBackendCallbacksOutsideWriteAccess) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="8" height="6" fill="red" />
  )svg");
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  const std::uint64_t initialRevision = document.handle()->revision();

  EXPECT_CALL(renderer, beginFrame(_)).WillOnce([&document](const RenderViewport&) {
    EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
  });
  EXPECT_CALL(renderer, endFrame()).Times(1);

  driver.draw(document);

  EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
  EXPECT_EQ(document.handle()->revision(), initialRevision);
}

TEST_F(RendererDriverTest, NonFiniteViewportDoesNotCastBeforeBackendValidation) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="8" height="6" fill="red" />
  )svg");
  RenderViewport viewport;
  viewport.size = Vector2d(std::numeric_limits<double>::infinity(), 16.0);
  viewport.devicePixelRatio = 1.0;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  driver.draw(document, viewport, Transform2d());
}

TEST_F(RendererDriverTest, EmitsClipPathsWhenPresent) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <clipPath id="clip">
        <rect x="1" y="2" width="4" height="4" />
      </clipPath>
    </defs>
    <g clip-path="url(#clip)">
      <rect x="0" y="0" width="6" height="6" />
    </g>
  )svg",
                                      Vector2i(8, 8));

  const bool hasClipComponents =
      !document.registry().view<components::ComputedClipPathsComponent>().empty();

  int clipPushCount = 0;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));
  EXPECT_CALL(renderer, pushClip(_))
      .Times(::testing::AnyNumber())
      .WillRepeatedly([&](const ResolvedClip& clip) {
        if (!clip.empty()) {
          ++clipPushCount;
        }
      });
  EXPECT_CALL(renderer, popClip()).Times(::testing::AnyNumber());

  driver.draw(document);
  if (hasClipComponents) {
    EXPECT_GE(clipPushCount, 1);
  }
}

TEST_F(RendererDriverTest, NestedClipPathChainRendersNormallyAndOverBudgetFailsClosed) {
  auto makeChainBody = [](std::size_t depth) {
    std::string body =
        R"svg(<defs><clipPath id="c0"><rect x="1" y="1" width="6" height="6"/></clipPath>)svg";
    for (std::size_t i = 1; i < depth; ++i) {
      body += "<clipPath id=\"c" + std::to_string(i) + "\" clip-path=\"url(#c" +
              std::to_string(i - 1) +
              ")\"><rect x=\"1\" y=\"1\" width=\"6\" height=\"6\"/></clipPath>";
    }
    body +=
        "</defs><rect x=\"0\" y=\"0\" width=\"8\" height=\"8\" fill=\"green\" clip-path=\"url(#c" +
        std::to_string(depth - 1) + ")\"/>";
    return body;
  };

  {
    SVGDocument document = makeDocument(makeChainBody(4), Vector2i(8, 8));
    std::vector<ResolvedClip> pushedClips;
    EXPECT_CALL(renderer, beginFrame(_)).Times(1);
    EXPECT_CALL(renderer, endFrame()).Times(1);
    EXPECT_CALL(renderer, pushClip(_)).WillRepeatedly([&](const ResolvedClip& clip) {
      if (!clip.clipPaths.empty()) {
        pushedClips.push_back(clip);
      }
    });
    EXPECT_CALL(renderer, popClip()).Times(::testing::AnyNumber());

    driver.draw(document);
    ASSERT_THAT(pushedClips, SizeIs(1));
    EXPECT_GT(pushedClips.front().clipPaths.size(), 1u);
    EXPECT_FALSE(pushedClips.front().clipPaths.front().path.empty());
  }

  {
    SVGDocument document = makeDocument(makeChainBody(70), Vector2i(8, 8));
    std::vector<ResolvedClip> pushedClips;
    EXPECT_CALL(renderer, beginFrame(_)).Times(1);
    EXPECT_CALL(renderer, endFrame()).Times(1);
    EXPECT_CALL(renderer, pushClip(_)).WillRepeatedly([&](const ResolvedClip& clip) {
      if (!clip.clipPaths.empty()) {
        pushedClips.push_back(clip);
      }
    });
    EXPECT_CALL(renderer, popClip()).Times(::testing::AnyNumber());

    driver.draw(document);
    ASSERT_THAT(pushedClips, SizeIs(1));
    ASSERT_THAT(pushedClips.front().clipPaths, SizeIs(1));
    EXPECT_TRUE(pushedClips.front().clipPaths.front().path.empty());
  }
}

TEST_F(RendererDriverTest, ClipGeometryAdmissionStopsBeforeCopyingTheFirstOverCapShape) {
  constexpr std::size_t kMaximumClipShapes = RendererDriver::kMaximumClipGeometryPaths;
  const auto makeManyShapeClipDocument = [&](std::size_t shapeCount) {
    std::string svg = R"svg(<defs><clipPath id="clip">)svg";
    for (std::size_t i = 0; i < shapeCount; ++i) {
      svg += R"svg(<path d="M0 0L1 1"/>)svg";
    }
    svg += R"svg(</clipPath></defs><rect width="1" height="1" clip-path="url(#clip)"/>)svg";
    return makeDocument(svg, Vector2i(1, 1));
  };

  SVGDocument exactDocument = makeManyShapeClipDocument(kMaximumClipShapes);
  SVGDocument overDocument = makeManyShapeClipDocument(kMaximumClipShapes + 1u);

  EXPECT_CALL(renderer, pushClip(_))
      .WillOnce([=](const ResolvedClip& clip) {
        EXPECT_THAT(clip.clipPaths, SizeIs(kMaximumClipShapes));
      })
      .WillOnce([](const ResolvedClip& clip) {
        ASSERT_THAT(clip.clipPaths, SizeIs(1));
        EXPECT_TRUE(clip.clipPaths.front().path.empty());
      });

  driver.draw(exactDocument);
  driver.draw(overDocument);
}

TEST_F(RendererDriverTest, ClipGeometryAdmissionAggregatesAcrossTheTraversal) {
  constexpr std::size_t kMaximumClipShapes = RendererDriver::kMaximumClipGeometryPaths;
  std::string svg = R"svg(<defs><clipPath id="exact">)svg";
  for (std::size_t i = 0; i < kMaximumClipShapes; ++i) {
    svg += R"svg(<path d="M0 0L1 1"/>)svg";
  }
  svg += R"svg(</clipPath><clipPath id="extra"><path d="M0 0L1 1"/></clipPath></defs>
              <rect width="1" height="1" clip-path="url(#exact)"/>
              <rect width="1" height="1" clip-path="url(#extra)"/>)svg";
  SVGDocument document = makeDocument(svg, Vector2i(1, 1));

  EXPECT_CALL(renderer, pushClip(_))
      .WillOnce([=](const ResolvedClip& clip) {
        EXPECT_THAT(clip.clipPaths, SizeIs(kMaximumClipShapes));
      })
      .WillOnce([](const ResolvedClip& clip) {
        ASSERT_THAT(clip.clipPaths, SizeIs(1));
        EXPECT_TRUE(clip.clipPaths.front().path.empty());
      });

  driver.draw(document);
}

TEST_F(RendererDriverTest, ClipGeometryAdmissionPersistsAcrossCurrentFrameSubTraversals) {
  constexpr std::size_t kMaximumClipShapes = RendererDriver::kMaximumClipGeometryPaths;
  std::string svg = R"svg(<defs><clipPath id="exact">)svg";
  for (std::size_t i = 0; i < kMaximumClipShapes; ++i) {
    svg += R"svg(<path d="M0 0L1 1"/>)svg";
  }
  svg += R"svg(</clipPath><clipPath id="extra"><path d="M0 0L1 1"/></clipPath></defs>
              <rect width="1" height="1" clip-path="url(#exact)"/>
              <rect width="1" height="1" clip-path="url(#extra)"/>)svg";
  SVGDocument document = makeDocument(svg, Vector2i(1, 1));

  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  ASSERT_FALSE(warnings.hasWarnings());

  Entity exactEntity = entt::null;
  Entity extraEntity = entt::null;
  Registry& registry = document.registry();
  for (auto view = registry.view<components::RenderingInstanceComponent>();
       const Entity entity : view) {
    const auto& instance = view.get<components::RenderingInstanceComponent>(entity);
    const auto* clipPaths =
        instance.styleHandle(registry).try_get<components::ComputedClipPathsComponent>();
    if (clipPaths == nullptr) {
      continue;
    }
    if (clipPaths->flattenedCount() == kMaximumClipShapes) {
      exactEntity = entity;
    } else if (clipPaths->flattenedCount() == 1u) {
      extraEntity = entity;
    }
  }
  ASSERT_TRUE(exactEntity != entt::null);
  ASSERT_TRUE(extraEntity != entt::null);

  EXPECT_CALL(renderer, pushClip(_))
      .WillOnce([=](const ResolvedClip& clip) {
        EXPECT_THAT(clip.clipPaths, SizeIs(kMaximumClipShapes));
      })
      .WillOnce([](const ResolvedClip& clip) {
        ASSERT_THAT(clip.clipPaths, SizeIs(1));
        EXPECT_TRUE(clip.clipPaths.front().path.empty());
      });

  const RenderViewport viewport{.size = Vector2d(1.0, 1.0), .devicePixelRatio = 1.0};
  driver.drawEntityRangeIntoCurrentFrame(registry, exactEntity, exactEntity, viewport,
                                         Transform2d());
  driver.drawEntityRangeIntoCurrentFrame(registry, extraEntity, extraEntity, viewport,
                                         Transform2d());
}

TEST_F(RendererDriverTest, RepeatedOverCapClipStopsPreflightAfterFirstRejection) {
  constexpr std::size_t kMaximumClipShapes = RendererDriver::kMaximumClipGeometryPaths;
  std::string svg = R"svg(<defs><clipPath id="over">)svg";
  for (std::size_t i = 0; i < kMaximumClipShapes + 1u; ++i) {
    svg += R"svg(<path d="M0 0L1 1"/>)svg";
  }
  svg += R"svg(</clipPath></defs>
              <rect width="1" height="1" clip-path="url(#over)"/>
              <rect width="1" height="1" clip-path="url(#over)"/>)svg";
  SVGDocument document = makeDocument(svg, Vector2i(1, 1));
  RendererDriver::SecurityStats stats;
  RendererDriver boundedDriver(renderer, /*verbose=*/false, &stats);

  EXPECT_CALL(renderer, pushClip(_)).Times(2).WillRepeatedly([](const ResolvedClip& clip) {
    ASSERT_THAT(clip.clipPaths, SizeIs(1));
    EXPECT_TRUE(clip.clipPaths.front().path.empty());
  });

  boundedDriver.draw(document);

  EXPECT_TRUE(stats.clipGeometryCopyRejected);
  EXPECT_EQ(stats.clipGeometryPathsPreflighted, kMaximumClipShapes + 1u);
}

TEST_F(RendererDriverTest, SharedFilterBudgetStillResetsClipDiagnosticsPerDriverFrame) {
  RendererFilterPreparationBudget sharedFilterBudget;
  ON_CALL(renderer, filterPreparationBudget()).WillByDefault(testing::Return(&sharedFilterBudget));

  constexpr std::size_t kMaximumClipShapes = RendererDriver::kMaximumClipGeometryPaths;
  std::string overSvg = R"svg(<defs><clipPath id="over">)svg";
  for (std::size_t i = 0; i < kMaximumClipShapes + 1u; ++i) {
    overSvg += R"svg(<path d="M0 0L1 1"/>)svg";
  }
  overSvg += R"svg(</clipPath></defs><rect width="1" height="1" clip-path="url(#over)"/>)svg";
  SVGDocument overDocument = makeDocument(overSvg, Vector2i(1, 1));
  SVGDocument cleanDocument = makeDocument(R"svg(<rect width="1" height="1"/>)svg", Vector2i(1, 1));

  RendererDriver::SecurityStats stats;
  RendererDriver overDriver(renderer, /*verbose=*/false, &stats);
  RendererDriver cleanDriver(renderer, /*verbose=*/false, &stats);
  overDriver.draw(overDocument);
  ASSERT_TRUE(stats.clipGeometryCopyRejected);
  ASSERT_EQ(stats.clipGeometryPathsPreflighted, kMaximumClipShapes + 1u);

  cleanDriver.draw(cleanDocument);
  EXPECT_FALSE(stats.clipGeometryCopyRejected);
  EXPECT_EQ(stats.clipGeometryPathsPreflighted, 0u);
}

TEST_F(RendererDriverTest, EmitsTextDrawCallsForSolidFill) {
  SVGDocument document = makeDocument(R"svg(
    <text x="2" y="3" fill="#00FF00">hi</text>
  )svg",
                                      Vector2i(12, 12));

  auto installTextFixture = [&]() {
    Entity textEntity = document.registry().create();
    auto& textInstance =
        document.registry().emplace<components::RenderingInstanceComponent>(textEntity);
    textInstance.dataEntity = textEntity;
    textInstance.worldFromEntityTransform = Transform2d();
    textInstance.resolvedFill = PaintServer::Solid(css::Color(css::RGBA::RGB(0, 255, 0)));

    const Vector2i canvasSize = document.canvasSize();
    document.registry().emplace<components::ComputedViewBoxComponent>(
        textEntity, Box2d(Vector2d(), Vector2d(static_cast<double>(canvasSize.x),
                                               static_cast<double>(canvasSize.y))));

    components::ComputedStyleComponent style;
    PropertyRegistry properties;
    const css::Specificity inlineSpecificity = css::Specificity::FromABC(1, 0, 0);
    properties.opacity.set(1.0, inlineSpecificity);
    properties.color.set(css::Color(css::RGBA(0, 0, 0, 255)), inlineSpecificity);
    properties.strokeOpacity.set(1.0, inlineSpecificity);
    properties.fontFamily.set(SmallVector<RcString, 1>{RcString("sans-serif")}, inlineSpecificity);
    properties.fontSize.set(Lengthd(12, Lengthd::Unit::None), inlineSpecificity);
    style.style = std::make_shared<components::ComputedStyle>(properties);
    document.registry().emplace<components::ComputedStyleComponent>(textEntity, style);

    components::ComputedTextComponent text;
    components::ComputedTextComponent::TextSpan span;
    span.text = RcString("hi");
    span.start = 0;
    span.end = 2;
    span.xList.push_back(Lengthd(2, Lengthd::Unit::None));
    span.yList.push_back(Lengthd(3, Lengthd::Unit::None));
    span.startsNewChunk = true;
    text.spans.push_back(std::move(span));
    document.registry().emplace<components::ComputedTextComponent>(textEntity, text);
  };
  installTextFixture();

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(
      renderer,
      drawText(_, _, Field(&TextParams::fillColor, Eq(css::Color(css::RGBA(0, 255, 0, 255))))))
      .Times(AtLeast(1));

  driver.draw(document);
}

TEST_F(RendererDriverTest, ResolvesSpanStrokeAndDecorationPaintFromTextStyle) {
  SVGDocument document = makeDocument(R"svg(
    <g fill="red" stroke="red" stroke-width="1" text-decoration="line-through">
      <text x="50" y="100" fill="rgb(255,255,0)" stroke="rgb(0,128,0)"
            font-family="sans-serif" font-size="48">
        <tspan fill="rgb(0,0,255)" stroke="rgb(128,128,128)">Text</tspan>
      </text>
    </g>
  )svg",
                                      Vector2i(200, 200));

  auto expectSolidColor = [](const components::ResolvedPaintServer& paint,
                             const css::RGBA& expected) {
    const auto* solid = std::get_if<PaintServer::Solid>(&paint);
    ASSERT_NE(solid, nullptr);
    EXPECT_EQ(solid->color.resolve(css::RGBA(0, 0, 0, 255), 1.0f), expected);
  };

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillOnce([&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
        const auto spanIt =
            std::find_if(text.spans.begin(), text.spans.end(), [](const auto& span) {
              return std::string_view(span.text).substr(span.start, span.end - span.start) ==
                     "Text";
            });

        ASSERT_NE(spanIt, text.spans.end());
        EXPECT_EQ(spanIt->textDecoration, TextDecoration::LineThrough);
        expectSolidColor(spanIt->resolvedStroke, css::RGBA(128, 128, 128, 255));
        ASSERT_THAT(spanIt->decorations, testing::NotNull());
        ASSERT_EQ(spanIt->decorations->origins().size(), 1u);
        expectSolidColor(spanIt->decorations->origins()[0].fill, css::RGBA(255, 255, 0, 255));
        expectSolidColor(spanIt->decorations->origins()[0].stroke, css::RGBA(0, 128, 0, 255));
      });

  driver.draw(document);
}

TEST_F(RendererDriverTest, FirstLetterPseudoDecorationUsesPseudoPaintAndFont) {
  SVGDocument document = makeDocument(R"svg(
    <style>
      text { fill: black; font-size: 12px; }
      text::first-letter { fill: red; font-size: 36px; text-decoration: underline; }
    </style>
    <text x="10" y="50">Abc</text>
  )svg",
                                      Vector2i(200, 100));

  auto expectSolidColor = [](const components::ResolvedPaintServer& paint,
                             const css::RGBA& expected) {
    const auto* solid = std::get_if<PaintServer::Solid>(&paint);
    ASSERT_THAT(solid, testing::NotNull());
    EXPECT_THAT(solid->color.resolve(css::RGBA(0, 0, 0, 255), 1.0f), Eq(expected));
  };

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillOnce([&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
        const auto firstIt =
            std::find_if(text.spans.begin(), text.spans.end(), [](const auto& span) {
              return std::string_view(span.text).substr(span.start, span.end - span.start) == "A";
            });
        ASSERT_NE(firstIt, text.spans.end());
        EXPECT_THAT(firstIt->textDecoration, Eq(TextDecoration::Underline));
        ASSERT_THAT(firstIt->decorations, testing::NotNull());
        ASSERT_THAT(firstIt->decorations->origins(), SizeIs(1));
        const auto& origin = firstIt->decorations->origins()[0];
        EXPECT_THAT(origin.lines, Eq(TextDecoration::Underline));
        expectSolidColor(origin.fill, css::RGBA(255, 0, 0, 255));
        ASSERT_TRUE(origin.font.has_value());
        EXPECT_FLOAT_EQ(origin.font->usedSizePx, 36.0f);
      });

  driver.draw(document);
}

TEST_F(RendererDriverTest, FirstLineAndFirstLetterKeepSeparateDecorationOrigins) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <style>
      text { fill: black; font-size: 12px; }
      text::first-line { fill: blue; font-size: 20px; text-decoration: underline; }
      text::first-letter { fill: red; font-size: 36px; text-decoration: overline; }
    </style>
    <text x="10" y="50">Abc</text>
  )svg",
                                      Vector2i(200, 100));

  auto expectSolidColor = [](const components::ResolvedPaintServer& paint,
                             const css::RGBA& expected) {
    const auto* solid = std::get_if<PaintServer::Solid>(&paint);
    ASSERT_THAT(solid, testing::NotNull());
    EXPECT_THAT(solid->color.resolve(css::RGBA(0, 0, 0, 255), 1.0f), Eq(expected));
  };

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillOnce([&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
        const auto firstIt =
            std::find_if(text.spans.begin(), text.spans.end(), [](const auto& span) {
              return std::string_view(span.text).substr(span.start, span.end - span.start) == "A";
            });
        const auto restIt =
            std::find_if(text.spans.begin(), text.spans.end(), [](const auto& span) {
              return std::string_view(span.text).substr(span.start, span.end - span.start) == "bc";
            });
        ASSERT_NE(firstIt, text.spans.end());
        ASSERT_NE(restIt, text.spans.end());

        EXPECT_THAT(firstIt->textDecoration,
                    Eq(TextDecoration::Underline | TextDecoration::Overline));
        ASSERT_THAT(firstIt->decorations, testing::NotNull());
        ASSERT_THAT(firstIt->decorations->origins(), SizeIs(2));
        const auto& lineOrigin = firstIt->decorations->origins()[0];
        EXPECT_THAT(lineOrigin.lines, Eq(TextDecoration::Underline));
        expectSolidColor(lineOrigin.fill, css::RGBA(0, 0, 255, 255));
        ASSERT_THAT(lineOrigin.font, testing::Optional(testing::_));
        EXPECT_FLOAT_EQ(lineOrigin.font->usedSizePx, 20.0f);

        const auto& letterOrigin = firstIt->decorations->origins()[1];
        EXPECT_THAT(letterOrigin.lines, Eq(TextDecoration::Overline));
        expectSolidColor(letterOrigin.fill, css::RGBA(255, 0, 0, 255));
        ASSERT_THAT(letterOrigin.font, testing::Optional(testing::_));
        EXPECT_FLOAT_EQ(letterOrigin.font->usedSizePx, 36.0f);

        EXPECT_THAT(restIt->textDecoration, Eq(TextDecoration::Underline));
        ASSERT_THAT(restIt->decorations, testing::NotNull());
        ASSERT_THAT(restIt->decorations->origins(), SizeIs(1));
        expectSolidColor(restIt->decorations->origins()[0].fill, css::RGBA(0, 0, 255, 255));
        ASSERT_THAT(restIt->decorations->origins()[0].font, testing::Optional(testing::_));
        EXPECT_FLOAT_EQ(restIt->decorations->origins()[0].font->usedSizePx, 20.0f);
      });

  driver.draw(document);
}

TEST_F(RendererDriverTest, FirstLineDecorationPreservedAcrossNestedTspan) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <style>
      text { fill: black; font-size: 12px; }
      text::first-line { fill: blue; font-size: 20px; text-decoration: underline; }
      text::first-letter { fill: red; font-size: 36px; text-decoration: overline; }
    </style>
    <text x="10" y="50"><tspan fill="green">Abc</tspan></text>
  )svg",
                                      Vector2i(200, 100));

  auto expectSolidColor = [](const components::ResolvedPaintServer& paint,
                             const css::RGBA& expected) {
    const auto* solid = std::get_if<PaintServer::Solid>(&paint);
    ASSERT_THAT(solid, testing::NotNull());
    EXPECT_THAT(solid->color.resolve(css::RGBA(0, 0, 0, 255), 1.0f), Eq(expected));
  };

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillOnce([&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
        const auto firstIt =
            std::find_if(text.spans.begin(), text.spans.end(), [](const auto& span) {
              return std::string_view(span.text).substr(span.start, span.end - span.start) == "A";
            });
        const auto restIt =
            std::find_if(text.spans.begin(), text.spans.end(), [](const auto& span) {
              return std::string_view(span.text).substr(span.start, span.end - span.start) == "bc";
            });
        ASSERT_NE(firstIt, text.spans.end());
        ASSERT_NE(restIt, text.spans.end());

        EXPECT_THAT(firstIt->textDecoration,
                    Eq(TextDecoration::Underline | TextDecoration::Overline));
        ASSERT_THAT(firstIt->decorations, testing::NotNull());
        ASSERT_THAT(firstIt->decorations->origins(), SizeIs(2));
        expectSolidColor(firstIt->decorations->origins()[0].fill, css::RGBA(0, 0, 255, 255));
        expectSolidColor(firstIt->decorations->origins()[1].fill, css::RGBA(255, 0, 0, 255));

        EXPECT_THAT(restIt->textDecoration, Eq(TextDecoration::Underline));
        ASSERT_THAT(restIt->decorations, testing::NotNull());
        ASSERT_THAT(restIt->decorations->origins(), SizeIs(1));
        EXPECT_THAT(restIt->decorations->origins()[0].lines, Eq(TextDecoration::Underline));
        expectSolidColor(restIt->decorations->origins()[0].fill, css::RGBA(0, 0, 255, 255));
      });

  driver.draw(document);
}

TEST_F(RendererDriverTest, IncrementalStylesheetEditUpdatesFirstLetterPseudoStyle) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <style id="s">
      text { fill: black; font-size: 24px; }
      text::first-letter { fill: red; }
    </style>
    <text x="10" y="50">Abc</text>
  )svg",
                                      Vector2i(200, 100));

  css::RGBA observedFirstFill(0, 0, 0, 0);
  auto captureFirstFill = [&](Registry&, const components::ComputedTextComponent& text,
                              const TextParams&) {
    const auto firstIt = std::find_if(text.spans.begin(), text.spans.end(), [](const auto& span) {
      return std::string_view(span.text).substr(span.start, span.end - span.start) == "A";
    });
    ASSERT_NE(firstIt, text.spans.end());
    const auto* solid = std::get_if<PaintServer::Solid>(&firstIt->resolvedFill);
    ASSERT_THAT(solid, testing::NotNull());
    observedFirstFill = solid->color.resolve(css::RGBA(0, 0, 0, 255), 1.0f);
  };
  EXPECT_CALL(renderer, beginFrame(_)).Times(2);
  EXPECT_CALL(renderer, endFrame()).Times(2);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(2));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(2));
  EXPECT_CALL(renderer, drawText(_, _, _)).Times(2).WillRepeatedly(captureFirstFill);

  driver.draw(document);
  EXPECT_THAT(observedFirstFill, Eq(css::RGBA(255, 0, 0, 255)));

  const auto styleEl = document.querySelector("#s");
  ASSERT_THAT(styleEl, testing::Optional(testing::_));
  styleEl->cast<SVGStyleElement>().setContents(
      "text { fill: black; font-size: 24px; }\n"
      "text::first-letter { fill: blue; }\n");

  driver.draw(document);
  EXPECT_THAT(observedFirstFill, Eq(css::RGBA(0, 0, 255, 255)));
}

TEST_F(RendererDriverTest, FirstLetterPseudoPatternStagesPatternSlot) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <pattern id="p" width="4" height="4" patternUnits="userSpaceOnUse">
        <rect width="4" height="4" fill="red"/>
      </pattern>
    </defs>
    <style>
      text { fill: black; font-size: 24px; }
      text::first-letter { fill: url(#p); }
    </style>
    <text x="10" y="50">Abc</text>
  )svg",
                                      Vector2i(200, 100));

  int beginPatternCount = 0;
  std::vector<std::uint64_t> spanSlots;
  int drawPathInPattern = 0;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, beginPatternTile(_, _))
      .WillRepeatedly([&](const Box2d&, const Transform2d&) {
        ++beginPatternCount;
        return true;
      });
  EXPECT_CALL(renderer, endPatternTile(_, _))
      .WillRepeatedly([&](bool, std::optional<std::uint64_t> spanSlot) {
        if (spanSlot.has_value()) {
          spanSlots.push_back(*spanSlot);
        }
      });
  EXPECT_CALL(renderer, drawPath(_, _))
      .Times(AtLeast(1))
      .WillRepeatedly([&](const PathShape&, const StrokeParams&) {
        if (beginPatternCount > 0 && spanSlots.empty()) {
          ++drawPathInPattern;
        }
      });
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillOnce([&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
        const auto firstIt =
            std::find_if(text.spans.begin(), text.spans.end(), [](const auto& span) {
              return std::string_view(span.text).substr(span.start, span.end - span.start) == "A";
            });
        const auto restIt =
            std::find_if(text.spans.begin(), text.spans.end(), [](const auto& span) {
              return std::string_view(span.text).substr(span.start, span.end - span.start) == "bc";
            });
        ASSERT_NE(firstIt, text.spans.end());
        ASSERT_NE(restIt, text.spans.end());
        ASSERT_THAT(spanSlots, SizeIs(1));
        EXPECT_THAT(firstIt->fillPatternSlot, testing::Optional(spanSlots[0]));
        EXPECT_THAT(restIt->fillPatternSlot, Eq(std::nullopt));
      });

  driver.draw(document);
  EXPECT_EQ(beginPatternCount, 1);
  EXPECT_GE(drawPathInPattern, 1);
}

TEST_F(RendererDriverTest, EmitsImageDrawCallsWithClipAndTransform) {
  SVGDocument document = makeDocument(R"svg(
    <image x="1" y="1" width="4" height="2" href="dummy.png"
           image-rendering="high-quality" />
  )svg",
                                      Vector2i(10, 8));

  auto images = document.registry().view<components::ImageComponent>();
  ASSERT_FALSE(images.empty());

  for (const Entity entity : images) {
    auto& loaded = document.registry().emplace<components::LoadedImageComponent>(entity);
    loaded.image = ImageResource{};
    loaded.image->width = 2;
    loaded.image->height = 3;
    loaded.image->data = std::vector<uint8_t>(
        static_cast<size_t>(loaded.image->width * loaded.image->height * 4), 255);
  }

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, pushTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, popTransform()).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, pushClip(HasClipRect())).Times(AtLeast(1));

  EXPECT_CALL(renderer,
              drawImage(_, AllOf(Field(&ImageParams::targetRect, BoxSizeEq(Vector2d(2, 3))),
                                 Field(&ImageParams::imageRendering, ImageRendering::HighQuality))))
      .Times(AtLeast(1));

  driver.draw(document);
}

TEST_F(RendererDriverTest, ProjectsInlineUseViewportClipThroughInstanceTransform) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <svg id="inner" x="40" y="40" width="80" height="80">
        <circle cx="100" cy="100" r="120" fill="green"/>
      </svg>
    </defs>
    <use href="#inner" width="100" height="150"/>
  )svg",
                                      Vector2i(200, 200));
  Transform2d currentTransform;
  std::vector<Box2d> projectedClipRects;
  ON_CALL(renderer, setTransform(_)).WillByDefault([&](const Transform2d& transform) {
    currentTransform = transform;
  });
  ON_CALL(renderer, pushClip(_)).WillByDefault([&](const ResolvedClip& clip) {
    if (clip.clipRect) {
      projectedClipRects.push_back(currentTransform.transformBox(*clip.clipRect));
    }
  });

  driver.draw(document);

  EXPECT_THAT(projectedClipRects,
              testing::Contains(Box2d(Vector2d(40.0, 40.0), Vector2d(140.0, 190.0))));
}

TEST_F(RendererDriverTest, AppliesDefaultPreserveAspectRatioWhenComponentMissing) {
  SVGDocument document = makeDocument(R"svg(
    <image x="2" y="0" width="6" height="4" href="dummy.png" />
  )svg",
                                      Vector2i(12, 6));

  auto images = document.registry().view<components::ImageComponent>();
  ASSERT_FALSE(images.empty());

  std::vector<Transform2d> transforms;
  EXPECT_CALL(renderer, pushTransform(_))
      .Times(testing::AtLeast(1))
      .WillRepeatedly([&](const Transform2d& transform) { transforms.push_back(transform); });

  const Box2d bounds = Box2d::FromXYWH(2, 0, 6, 4);

  for (const Entity entity : images) {
    document.registry().remove<components::PreserveAspectRatioComponent>(entity);

    auto& loaded = document.registry().emplace<components::LoadedImageComponent>(entity);
    loaded.image = ImageResource{};
    loaded.image->width = 3;
    loaded.image->height = 2;
    loaded.image->data = std::vector<uint8_t>(
        static_cast<size_t>(loaded.image->width * loaded.image->height * 4), 255);

    const Box2d intrinsicSize =
        Box2d::WithSize(Vector2d(loaded.image->width, loaded.image->height));
    const Transform2d expectedTransform =
        PreserveAspectRatio::Default().elementContentFromViewBoxTransform(bounds, intrinsicSize);
    EXPECT_THAT(transforms,
                testing::Not(testing::Contains(TransformNear(expectedTransform, 1e-6))));
  }

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, pushClip(HasClipRect())).Times(AtLeast(1));
  EXPECT_CALL(renderer, popClip()).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawImage(_, _)).Times(AtLeast(1));
  EXPECT_CALL(renderer, popTransform()).Times(AtLeast(1));

  driver.draw(document);

  const Box2d intrinsicSize = Box2d::WithSize(Vector2d(3, 2));
  const Transform2d expectedTransform =
      PreserveAspectRatio::Default().elementContentFromViewBoxTransform(bounds, intrinsicSize);
  EXPECT_THAT(transforms, testing::Contains(TransformNear(expectedTransform, 1e-6)));
}

TEST_F(RendererDriverTest, EmitsMaskSequenceForMaskedElement) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <mask id="m">
        <rect x="0" y="0" width="8" height="8" fill="white" />
      </mask>
    </defs>
    <rect x="0" y="0" width="8" height="8" fill="blue" mask="url(#m)" />
  )svg",
                                      Vector2i(8, 8));

  // Track the call sequence for mask operations.
  int pushMaskCount = 0;
  int transitionCount = 0;
  int popMaskCount = 0;
  int drawPathAfterTransition = 0;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));

  EXPECT_CALL(renderer, pushMask(_, MaskType::Luminance))
      .WillRepeatedly([&](const std::optional<Box2d>&, MaskType) { ++pushMaskCount; });
  EXPECT_CALL(renderer, transitionMaskToContent()).WillRepeatedly([&]() {
    EXPECT_GE(pushMaskCount, 1) << "transitionMaskToContent called before pushMask";
    ++transitionCount;
  });
  EXPECT_CALL(renderer, popMask()).WillRepeatedly([&]() {
    EXPECT_GE(transitionCount, 1) << "popMask called before transitionMaskToContent";
    ++popMaskCount;
  });

  // The mask content and the masked element both emit drawPath calls.
  EXPECT_CALL(renderer, drawPath(_, _))
      .Times(AtLeast(1))
      .WillRepeatedly([&](const PathShape&, const StrokeParams&) {
        if (transitionCount > 0) {
          ++drawPathAfterTransition;
        }
      });

  driver.draw(document);

  EXPECT_GE(pushMaskCount, 1) << "pushMask should be called at least once";
  EXPECT_GE(transitionCount, 1) << "transitionMaskToContent should be called at least once";
  EXPECT_GE(popMaskCount, 1) << "popMask should be called at least once";
  EXPECT_EQ(pushMaskCount, popMaskCount) << "pushMask and popMask should be paired";
  EXPECT_GE(drawPathAfterTransition, 1)
      << "The masked element should be drawn after transitionMaskToContent";
}

class RendererGroupMaskTest : public RendererDriverTest,
                              public testing::WithParamInterface<bool> {};

TEST_P(RendererGroupMaskTest, KeepsMaskActiveThroughChildrenAndRestoresForSibling) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
        <rect width="4" height="8" fill="white" />
      </mask>
    </defs>
    <g mask="url(#m)">
      <rect width="8" height="4" fill="red" />
      <g><rect y="4" width="8" height="4" fill="blue" /></g>
    </g>
    <rect x="12" width="4" height="8" fill="green" />
  )svg");

  std::vector<std::string_view> events;
  EXPECT_CALL(renderer, pushMask(_, MaskType::Luminance))
      .WillOnce([&](const std::optional<Box2d>&, MaskType) { events.push_back("push"); });
  EXPECT_CALL(renderer, transitionMaskToContent()).WillOnce([&]() { events.push_back("content"); });
  EXPECT_CALL(renderer, popMask()).WillOnce([&]() { events.push_back("pop"); });
  EXPECT_CALL(renderer, drawPath(_, _)).WillRepeatedly([&](const PathShape&, const StrokeParams&) {
    events.push_back("draw");
  });

  if (GetParam()) {
    EXPECT_THAT(driver.drawInterruptibly(document, RenderViewport{.size = Vector2d(16, 16)},
                                         Transform2d(), []() { return false; }),
                Eq(true));
  } else {
    driver.draw(document);
  }

  EXPECT_THAT(events,
              testing::ElementsAre("push", "draw", "content", "draw", "draw", "pop", "draw"));
}

INSTANTIATE_TEST_SUITE_P(Traversal, RendererGroupMaskTest, testing::Bool());

TEST_F(RendererDriverTest, EmitsMaskTypeFromReferencedMaskStyle) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <mask id="m" style="mask-type: alpha">
        <rect x="0" y="0" width="8" height="8" fill="black" />
      </mask>
    </defs>
    <rect x="0" y="0" width="8" height="8" fill="blue" mask="url(#m)" />
  )svg",
                                      Vector2i(8, 8));

  EXPECT_CALL(renderer, pushMask(_, MaskType::Alpha)).Times(1);

  driver.draw(document);
}

TEST_F(RendererDriverTest, EmitsIsolatedLayerForOpacity) {
  SVGDocument document = makeDocument(R"svg(
    <g opacity="0.5">
      <rect x="0" y="0" width="6" height="6" fill="red" />
    </g>
  )svg",
                                      Vector2i(8, 8));

  int pushLayerCount = 0;
  int popLayerCount = 0;
  double capturedOpacity = -1.0;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));

  EXPECT_CALL(renderer, pushIsolatedLayer(_, _))
      .WillRepeatedly([&](double opacity, MixBlendMode blendMode) {
        ++pushLayerCount;
        capturedOpacity = opacity;
        EXPECT_EQ(blendMode, MixBlendMode::Normal) << "Default blend mode should be Normal";
      });
  EXPECT_CALL(renderer, popIsolatedLayer()).WillRepeatedly([&]() { ++popLayerCount; });

  driver.draw(document);

  EXPECT_GE(pushLayerCount, 1) << "pushIsolatedLayer should be called for opacity < 1.0";
  EXPECT_EQ(pushLayerCount, popLayerCount) << "push/pop should be paired";
  EXPECT_NEAR(capturedOpacity, 0.5, 1e-9) << "Opacity should be 0.5";
}

TEST_F(RendererDriverTest, EmitsIsolatedLayerForMixBlendMode) {
  SVGDocument document = makeDocument(R"svg(
    <g style="mix-blend-mode: multiply">
      <rect x="0" y="0" width="4" height="4" fill="green" />
    </g>
  )svg",
                                      Vector2i(8, 8));

  bool foundMultiplyBlend = false;
  int pushLayerCount = 0;
  int popLayerCount = 0;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));

  EXPECT_CALL(renderer, pushIsolatedLayer(_, _))
      .WillRepeatedly([&](double opacity, MixBlendMode blendMode) {
        ++pushLayerCount;
        if (blendMode == MixBlendMode::Multiply) {
          foundMultiplyBlend = true;
          EXPECT_NEAR(opacity, 1.0, 1e-9) << "Opacity should be 1.0 when only blend mode is set";
        }
      });
  EXPECT_CALL(renderer, popIsolatedLayer()).WillRepeatedly([&]() { ++popLayerCount; });

  driver.draw(document);

  EXPECT_TRUE(foundMultiplyBlend)
      << "A pushIsolatedLayer call with Multiply blend mode is expected";
  EXPECT_EQ(pushLayerCount, popLayerCount) << "push/pop should be paired";
}

TEST_F(RendererDriverTest, EmitsPatternTileForPatternFill) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <pattern id="pat" x="0" y="0" width="4" height="4" patternUnits="userSpaceOnUse">
        <rect x="0" y="0" width="2" height="2" fill="red" />
      </pattern>
    </defs>
    <rect x="0" y="0" width="8" height="8" fill="url(#pat)" />
  )svg",
                                      Vector2i(8, 8));

  int beginPatternCount = 0;
  int endPatternCount = 0;
  int drawPathInPattern = 0;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));

  EXPECT_CALL(renderer, beginPatternTile(_, _))
      .WillRepeatedly([&](const Box2d& tileRect, const Transform2d&) {
        ++beginPatternCount;
        // Pattern tile should have the specified 4x4 size.
        EXPECT_NEAR(tileRect.width(), 4.0, 1e-6);
        EXPECT_NEAR(tileRect.height(), 4.0, 1e-6);
        return true;
      });
  EXPECT_CALL(renderer, endPatternTile(_, _))
      .WillRepeatedly([&](bool, std::optional<std::uint64_t>) { ++endPatternCount; });

  EXPECT_CALL(renderer, drawPath(_, _))
      .Times(AtLeast(1))
      .WillRepeatedly([&](const PathShape&, const StrokeParams&) {
        if (beginPatternCount > 0 && endPatternCount == 0) {
          ++drawPathInPattern;
        }
      });

  driver.draw(document);

  EXPECT_GE(beginPatternCount, 1) << "beginPatternTile should be called for pattern fill";
  EXPECT_EQ(beginPatternCount, endPatternCount) << "begin/end pattern tile should be paired";
  EXPECT_GE(drawPathInPattern, 1) << "Pattern content should be drawn between begin and end";
}

TEST_F(RendererDriverTest, TextStagesATileOnlyForASpansOwnPattern) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // Text whose spans paint only the text's own paint stages no span tile and records no span
  // pattern; a span pattern is staged once for every span that references it, as the instance's
  // entry 0. A span that the text system hides, by its own state or an ancestor's, paints no
  // glyphs, so its pattern is staged only when a shown span also references it.
  struct Case {
    std::string_view label;
    std::string_view content;
    int elementTiles;
    int spanTiles;
  };
  const std::array<Case, 7> cases = {{
      {"solid", R"svg(fill="red">Te<tspan fill="blue">xt</tspan>)svg", 0, 0},
      {"text_pattern",
       R"svg(fill="url(#a)">T<tspan fill="url(#a)">e</tspan><tspan fill="red">x</tspan>t)svg", 1,
       0},
      {"span_pattern",
       R"svg(fill="url(#a)">T<tspan fill="url(#b)">e</tspan><tspan fill="url(#b)">x</tspan>t)svg",
       1, 1},
      {"span_pattern_in_solid_text", R"svg(fill="red">Te<tspan stroke="url(#b)">xt</tspan>)svg", 0,
       1},
      {"span_pattern_under_hidden_span",
       R"svg(fill="red">Te<tspan display="none"><tspan fill="url(#b)">xt</tspan></tspan>)svg", 0,
       0},
      {"span_pattern_under_unmatched_language",
       R"svg(fill="red">Te<tspan systemLanguage="zz"><tspan fill="url(#b)">xt</tspan></tspan>)svg",
       0, 0},
      {"span_pattern_also_shown",
       R"svg(fill="red">T<tspan display="none"><tspan fill="url(#b)">e</tspan></tspan><tspan
           fill="url(#b)">xt</tspan>)svg",
       0, 1},
  }};
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.label);
    SVGDocument document = makeDocument(std::string(R"svg(<defs>
          <pattern id="a" width="4" height="4" patternUnits="userSpaceOnUse">
            <rect width="2" height="2" fill="red"/></pattern>
          <pattern id="b" width="4" height="4" patternUnits="userSpaceOnUse">
            <rect width="2" height="2" fill="blue"/></pattern>
        </defs><text id="text" x="2" y="20" font-size="16" )svg") +
                                            std::string(testCase.content) + "</text>",
                                        Vector2i(64, 32));
    int elementTiles = 0;
    std::vector<std::uint64_t> spanSlots;
    std::size_t spansWithSlots = 0;
    EXPECT_CALL(renderer, beginPatternTile(_, _)).WillRepeatedly(::testing::Return(true));
    EXPECT_CALL(renderer, endPatternTile(_, _))
        .WillRepeatedly([&](bool, std::optional<std::uint64_t> spanSlot) {
          if (spanSlot.has_value()) {
            spanSlots.push_back(*spanSlot);
          } else {
            ++elementTiles;
          }
        });
    EXPECT_CALL(renderer, drawText(_, _, _))
        .WillRepeatedly(
            [&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
              spansWithSlots += static_cast<std::size_t>(
                  std::count_if(text.spans.begin(), text.spans.end(), [](const auto& span) {
                    return span.fillPatternSlot.has_value() || span.strokePatternSlot.has_value();
                  }));
            });

    driver.draw(document);

    EXPECT_EQ(elementTiles, testCase.elementTiles);
    EXPECT_THAT(spanSlots, testing::SizeIs(testCase.spanTiles));
    const auto text = document.querySelector("#text");
    ASSERT_THAT(text, testing::Optional(testing::_));
    const int textDrawOrder =
        document.registry()
            .get<components::RenderingInstanceComponent>(text->unsafeEntityHandle().entity())
            .drawOrder;
    for (const std::uint64_t slot : spanSlots) {
      // Entry 0 of the span patterns of the text instance, in the first document drawn.
      EXPECT_EQ(slot & 0xFFFFu, 0u);
      EXPECT_EQ((slot >> 16) & 0xFFFFFFFFu, static_cast<std::uint32_t>(textDrawOrder));
      EXPECT_EQ(slot >> 48, 0u);
    }
    std::size_t recordedSpanPatterns = 0;
    for (auto&& [entity, instance] :
         document.registry().view<components::RenderingInstanceComponent>().each()) {
      recordedSpanPatterns += instance.spanPatternPaints.size();
    }
    EXPECT_EQ(recordedSpanPatterns, static_cast<std::size_t>(testCase.spanTiles));
    if (testCase.spanTiles == 0) {
      EXPECT_EQ(spansWithSlots, 0u);
    } else {
      EXPECT_GE(spansWithSlots, 1u);
    }
    ::testing::Mock::VerifyAndClearExpectations(&renderer);
  }
}

TEST_F(RendererDriverTest, RejectedPatternTileSkipsContentAndEndCommand) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <pattern id="pat" width="4" height="4" patternUnits="userSpaceOnUse">
        <rect width="2" height="2" fill="red" />
      </pattern>
    </defs>
    <rect width="8" height="8" fill="url(#pat)" />
  )svg",
                                      Vector2i(8, 8));

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, beginPatternTile(_, _)).WillOnce(::testing::Return(false));
  EXPECT_CALL(renderer, endPatternTile(_, _)).Times(0);
  EXPECT_CALL(renderer, drawPath(_, _)).Times(1);

  driver.draw(document);
}

TEST_F(RendererDriverTest, DrawsEllipseAndRectAsPath) {
  SVGDocument document = makeDocument(R"svg(
    <ellipse cx="6" cy="6" rx="4" ry="3" fill="blue" />
    <rect x="0" y="0" width="5" height="3" fill="red" />
  )svg",
                                      Vector2i(12, 12));

  int drawPathCount = 0;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));

  // The RendererDriver converts all shapes (ellipse, rect, etc.) to paths via
  // ComputedPathComponent, so drawPath should be called for each visible shape element.
  EXPECT_CALL(renderer, drawPath(_, _)).WillRepeatedly([&](const PathShape&, const StrokeParams&) {
    ++drawPathCount;
  });

  // drawRect and drawEllipse are backend-level optimizations, not used by RendererDriver.
  EXPECT_CALL(renderer, drawRect(_, _)).Times(0);
  EXPECT_CALL(renderer, drawEllipse(_, _)).Times(0);

  driver.draw(document);

  EXPECT_GE(drawPathCount, 2) << "Both the ellipse and the rect should be drawn via drawPath";
}

TEST_F(RendererDriverTest, AccumulatesTransformsForNestedGroups) {
  SVGDocument document = makeDocument(R"svg(
    <g transform="translate(10, 0)">
      <g transform="translate(0, 20)">
        <rect x="0" y="0" width="2" height="2" fill="red" />
      </g>
    </g>
  )svg",
                                      Vector2i(40, 40));

  std::vector<Transform2d> setTransformCalls;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));

  EXPECT_CALL(renderer, setTransform(_))
      .Times(AtLeast(1))
      .WillRepeatedly(
          [&](const Transform2d& transform) { setTransformCalls.push_back(transform); });

  driver.draw(document);

  // The inner rect should receive a combined translate(10, 20) transform.
  // The driver computes absolute transforms during preparation and sets them via setTransform.
  const Transform2d expectedCombined = Transform2d::Translate(Vector2d(10, 20));
  EXPECT_THAT(setTransformCalls, testing::Contains(TransformNear(expectedCombined, 1e-6)))
      << "setTransform should be called with the combined translate(10, 20) transform";

  // Also verify that the outer group's translate(10, 0) transform appears separately.
  const Transform2d outerTransform = Transform2d::Translate(Vector2d(10, 0));
  EXPECT_THAT(setTransformCalls, testing::Contains(TransformNear(outerTransform, 1e-6)))
      << "setTransform should be called with translate(10, 0) for the outer group";
}

TEST_F(RendererDriverTest, AppliesSurfaceTransformAfterEntityTransform) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="4" height="4" fill="red" transform="translate(10, 0)" />
  )svg",
                                      Vector2i(40, 40));

  std::vector<Transform2d> setTransformCalls;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setTransform(_))
      .Times(AtLeast(1))
      .WillRepeatedly(
          [&](const Transform2d& transform) { setTransformCalls.push_back(transform); });

  RenderViewport viewport;
  viewport.size = Vector2d(40, 40);
  viewport.devicePixelRatio = 1.0;
  driver.draw(document, viewport, Transform2d::Scale(2.0));

  const Transform2d expectedTransform =
      Transform2d::Translate(Vector2d(10.0, 0.0)) * Transform2d::Scale(2.0);
  EXPECT_THAT(setTransformCalls, testing::Contains(TransformNear(expectedTransform, 1e-6)))
      << "The editor output surface transform must be applied after entity-to-canvas transforms.";
}

// Every pass of a shape draw is placed with the shape's own CTM, `worldFromEntity *
// surfaceFromCanvas`. The `non-scaling-stroke` host-space stroke pass is the one pass that leaves
// that CTM to draw the mapped centerline, so it has to put it back: under `paint-order: stroke
// fill` the fill that follows draws with whatever the stroke pass left behind, and any reversal of
// the composition is visible once `surfaceFromCanvas` is not identity. The default paint order
// draws the fill before the stroke pass and is the control.
TEST_F(RendererDriverTest, HostSpaceStrokeRestoresShapeTransformForFollowingFill) {
  const Transform2d surfaceFromCanvas = Transform2d::Translate(Vector2d(10, 20));
  const Transform2d entityFromLocal = Transform2d::Scale(Vector2d(2, 1));
  const Transform2d expectedFillTransform = entityFromLocal * surfaceFromCanvas;

  // Records the renderer transform in effect at the fill-only `drawPath` of a single-shape
  // document, which is the CTM the fill is actually placed with.
  const auto fillTransformFor = [&](std::string_view paintOrderStyle) {
    ::testing::NiceMock<MockRendererInterface> probeRenderer;
    RendererDriver probeDriver{probeRenderer};

    SVGDocument document = makeDocument(
        std::string(
            R"svg(<path d="M 4 4 L 20 4" fill="red" stroke="black" stroke-width="4")svg"
            R"svg( transform="scale(2, 1)" vector-effect="non-scaling-stroke" style=")svg") +
            std::string(paintOrderStyle) + R"svg(" />)svg",
        Vector2i(80, 40));

    Transform2d currentTransform;
    bool fillOnlyPaint = false;
    std::optional<Transform2d> fillTransform;

    EXPECT_CALL(probeRenderer, setTransform(_)).WillRepeatedly([&](const Transform2d& transform) {
      currentTransform = transform;
    });
    EXPECT_CALL(probeRenderer, setPaint(_)).WillRepeatedly([&](const PaintParams& paint) {
      fillOnlyPaint = paint.drawFillComponent && !paint.drawStrokeComponent;
    });
    EXPECT_CALL(probeRenderer, drawPath(_, _))
        .WillRepeatedly([&](const PathShape& shape, const StrokeParams&) {
          if (fillOnlyPaint) {
            fillTransform = currentTransform;
          } else if (shape.hostFromLocal.has_value()) {
            // The host-space centerline is already in canvas space, so it is drawn with the
            // canvas-to-surface transform alone, and it carries the CTM that produced it.
            EXPECT_THAT(currentTransform, TransformNear(surfaceFromCanvas, 1e-6))
                << "the host-space stroke must be drawn with surfaceFromCanvas alone";
            EXPECT_THAT(*shape.hostFromLocal, TransformNear(entityFromLocal, 1e-6))
                << "the host-space geometry must carry the CTM that produced it";
          }
        });

    RenderViewport viewport;
    viewport.size = Vector2d(80, 40);
    viewport.devicePixelRatio = 1.0;
    probeDriver.draw(document, viewport, surfaceFromCanvas);
    return fillTransform;
  };

  const std::optional<Transform2d> defaultOrderFill = fillTransformFor("");
  ASSERT_TRUE(defaultOrderFill.has_value())
      << "the default paint order must emit a fill-only drawPath for this shape";
  EXPECT_THAT(*defaultOrderFill, TransformNear(expectedFillTransform, 1e-6))
      << "the control fill must use worldFromEntity * surfaceFromCanvas";

  const std::optional<Transform2d> strokeFirstFill = fillTransformFor("paint-order: stroke fill;");
  ASSERT_TRUE(strokeFirstFill.has_value())
      << "paint-order: stroke fill must emit a fill-only drawPath for this shape";
  EXPECT_THAT(*strokeFirstFill, TransformNear(expectedFillTransform, 1e-6))
      << "a fill drawn after the host-space stroke pass must keep the shape's own CTM";
}

TEST_F(RendererDriverTest, SurfaceTransformCullUsesEntityThenSurfaceOrder) {
  SVGDocument document = makeDocument(R"svg(
    <rect width="4" height="4" fill="red" transform="translate(100, 0)" />
  )svg",
                                      Vector2i(200, 40));

  int drawPathCount = 0;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).WillRepeatedly([&](const PathShape&, const StrokeParams&) {
    ++drawPathCount;
  });

  RenderViewport viewport;
  viewport.size = Vector2d(20, 20);
  viewport.devicePixelRatio = 1.0;
  driver.draw(document, viewport,
              Transform2d::Translate(Vector2d(-100.0, 0.0)) * Transform2d::Scale(2.0));

  EXPECT_EQ(drawPathCount, 1)
      << "The translated rect lands inside the bounded output only if culling applies the entity "
         "transform before the canvas-to-surface transform.";
}

TEST_F(RendererDriverTest, CullingUsesNonScalingStrokeAdjustedWidth) {
  // Under `vector-effect: non-scaling-stroke` with a downscaling CTM the
  // effective stroke width is larger than the authored value (the draw path
  // divides the local width by the CTM scale). The rect body lies entirely
  // left of the viewport: with scale(0.1), its device-space geometry spans
  // x in [-8, -2] and the authored 6px stroke only inflates that to
  // [-8.3, -1.7] - fully outside even with cull slack. The *effective* local
  // stroke is 6 / 0.1 = 60, whose right half reaches device x = 1, inside the
  // viewport. Culling must use the adjusted width, or this visible stroke
  // sliver is dropped.
  SVGDocument document = makeDocument(R"svg(
    <rect x="-80" y="0" width="60" height="1000" fill="none" stroke="red" stroke-width="6"
          vector-effect="non-scaling-stroke" transform="scale(0.1)" />
  )svg",
                                      Vector2i(100, 100));

  int drawPathCount = 0;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).WillRepeatedly([&](const PathShape&, const StrokeParams&) {
    ++drawPathCount;
  });

  RenderViewport viewport;
  viewport.size = Vector2d(100, 100);
  viewport.devicePixelRatio = 1.0;
  driver.draw(document, viewport, Transform2d());

  EXPECT_GE(drawPathCount, 1)
      << "A non-scaling-stroke whose effective width reaches into the viewport must not be "
         "culled based on the narrower authored stroke width.";
}

/// A stroke width written in a unit, with the outline that puts its reach onto the canvas.
struct UnitStrokeWidthCase {
  const char* name;
  const char* path;
  /// Right edge of the stroke: the outline's right edge, x = -18, plus half the resolved width.
  double strokeRightEdge;
};

/// Names the case in test failure output.
void PrintTo(const UnitStrokeWidthCase& testCase, std::ostream* os) {
  *os << testCase.name;
}

class RendererDriverUnitStrokeWidthTest
    : public RendererDriverTest,
      public ::testing::WithParamInterface<UnitStrokeWidthCase> {};

// The viewport cull and the range bounds pad a shape by the width the draw resolves. A thin outline
// left of a 400x100 canvas whose stroke reaches onto it (80, 58.3 and 96 user units wide) must be
// drawn and bounded on the canvas; its bare number (5, 20 or 1) would keep it off, and the cull
// would drop it.
TEST_P(RendererDriverUnitStrokeWidthTest, StrokeWidthUnitsResolveBeforeBounding) {
  SVGDocument document = makeDocument(GetParam().path, Vector2i(400, 100));

  int drawPathCount = 0;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setTransform(_)).Times(::testing::AnyNumber());
  EXPECT_CALL(renderer, drawPath(_, _)).WillRepeatedly([&](const PathShape&, const StrokeParams&) {
    ++drawPathCount;
  });
  RenderViewport viewport;
  viewport.size = Vector2d(400, 100);
  viewport.devicePixelRatio = 1.0;
  driver.draw(document, viewport, Transform2d());
  EXPECT_THAT(drawPathCount, Eq(1)) << "The viewport cull dropped a visible stroke";

  const auto element = document.querySelector("#stroke");
  ASSERT_THAT(element, testing::Ne(std::nullopt));
  const Entity entity = element->entityHandle().entity();
  const auto bounds = driver.computeEntityRangeBounds(
      document.registry(), entity, entity, RenderViewport{.size = Vector2d(400, 100)},
      Transform2d(), RendererDriver::EntityRangeBoundsOptions{.clipToCanvas = false});
  ASSERT_THAT(bounds, testing::Ne(std::nullopt));
  EXPECT_THAT(bounds->bottomRight.x, ::testing::DoubleNear(GetParam().strokeRightEdge, 1e-3))
      << "The range bounds must reach exactly as far as the resolved stroke";
}

// The outline is 4 units wide, so its own bounds are not degenerate and the cull can bound it.
INSTANTIATE_TEST_SUITE_P(
    Units, RendererDriverUnitStrokeWidthTest,
    ::testing::Values(
        UnitStrokeWidthCase{"em", R"svg(<path id="stroke" d="M -22 0 H -18 V 100 H -22 Z"
          stroke="red" stroke-width="5em" font-size="16" stroke-linejoin="round" fill="none"/>)svg",
                            -18.0 + 40.0},
        UnitStrokeWidthCase{"percent", R"svg(<path id="stroke" d="M -22 0 H -18 V 100 H -22 Z"
          stroke="red" stroke-width="20%" stroke-linejoin="round" fill="none"/>)svg",
                            -18.0 + 0.1 * std::sqrt((400.0 * 400.0 + 100.0 * 100.0) / 2.0)},
        UnitStrokeWidthCase{"inch", R"svg(<path id="stroke" d="M -22 0 H -18 V 100 H -22 Z"
          stroke="red" stroke-width="1in" stroke-linejoin="round" fill="none"/>)svg",
                            -18.0 + 48.0}),
    [](const ::testing::TestParamInfo<UnitStrokeWidthCase>& info) { return info.param.name; });

TEST_F(RendererDriverTest, EmitsIsolatedLayerForOpacityWithBlendMode) {
  SVGDocument document = makeDocument(R"svg(
    <g opacity="0.7" style="mix-blend-mode: screen">
      <rect x="0" y="0" width="6" height="6" fill="blue" />
    </g>
  )svg",
                                      Vector2i(8, 8));

  bool foundScreenWithOpacity = false;
  int pushLayerCount = 0;
  int popLayerCount = 0;

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));

  EXPECT_CALL(renderer, pushIsolatedLayer(_, _))
      .WillRepeatedly([&](double opacity, MixBlendMode blendMode) {
        ++pushLayerCount;
        if (blendMode == MixBlendMode::Screen) {
          foundScreenWithOpacity = true;
          EXPECT_NEAR(opacity, 0.7, 1e-9);
        }
      });
  EXPECT_CALL(renderer, popIsolatedLayer()).WillRepeatedly([&]() { ++popLayerCount; });

  driver.draw(document);

  EXPECT_TRUE(foundScreenWithOpacity)
      << "pushIsolatedLayer should be called with Screen blend mode and opacity 0.7";
  EXPECT_EQ(pushLayerCount, popLayerCount) << "push/pop should be paired";
}

TEST_F(RendererDriverTest, DrawEntityRangeDefersSubtreeCleanupAndAppliesBaseTransform) {
  SVGDocument document = makeDocument(R"svg(
    <g opacity="0.5">
      <rect x="1" y="2" width="6" height="4" fill="red" />
    </g>
  )svg",
                                      Vector2i(20, 20));

  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  ASSERT_FALSE(warnings.hasWarnings());

  Entity subtreeRoot = entt::null;
  Entity subtreeLast = entt::null;
  for (auto view = document.registry().view<components::RenderingInstanceComponent>();
       const Entity entity : view) {
    const auto& instance = view.get<components::RenderingInstanceComponent>(entity);
    if (instance.subtreeInfo.has_value()) {
      subtreeRoot = entity;
      subtreeLast = instance.subtreeInfo->lastRenderedEntity;
      break;
    }
  }

  ASSERT_TRUE(subtreeRoot != entt::null);
  ASSERT_TRUE(subtreeLast != entt::null);

  std::vector<Transform2d> transforms;
  int pushLayerCount = 0;
  int popLayerCount = 0;
  const Transform2d baseTransform = Transform2d::Translate(Vector2d(5, 7));

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_))
      .Times(AtLeast(1))
      .WillRepeatedly([&](const Transform2d& transform) { transforms.push_back(transform); });
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));
  EXPECT_CALL(renderer, pushIsolatedLayer(0.5, MixBlendMode::Normal))
      .WillOnce([&](double, MixBlendMode) { ++pushLayerCount; });
  EXPECT_CALL(renderer, popIsolatedLayer()).WillOnce([&]() { ++popLayerCount; });

  RenderViewport viewport;
  viewport.size = Vector2d(20, 20);
  viewport.devicePixelRatio = 1.0;

  driver.drawEntityRange(document.registry(), subtreeRoot, subtreeLast, viewport, baseTransform);

  EXPECT_EQ(pushLayerCount, 1);
  EXPECT_EQ(popLayerCount, 1);
  EXPECT_THAT(transforms, testing::Contains(TransformNear(baseTransform, 1e-6)));
}

TEST_F(RendererDriverTest, InterruptibleEntityRangeStopsBeforeSecondShape) {
  SVGDocument document = makeDocument(R"svg(
    <rect x="1" y="1" width="4" height="4" fill="red" />
    <rect x="7" y="1" width="4" height="4" fill="green" />
    <rect x="13" y="1" width="4" height="4" fill="blue" />
  )svg",
                                      Vector2i(20, 8));

  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  ASSERT_FALSE(warnings.hasWarnings());

  std::vector<Entity> pathEntities;
  RenderingInstanceView view(document.registry());
  while (!view.done()) {
    const auto& instance = view.get();
    if (instance.dataHandle(document.registry()).all_of<components::ComputedPathComponent>()) {
      pathEntities.push_back(view.currentEntity());
    }
    view.advance();
  }
  ASSERT_EQ(pathEntities.size(), 3u);

  int drawPathCount = 0;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, drawPath(_, _)).WillRepeatedly([&](const PathShape&, const StrokeParams&) {
    ++drawPathCount;
  });

  RenderViewport viewport;
  viewport.size = Vector2d(20, 8);
  viewport.devicePixelRatio = 1.0;

  const bool completed = driver.drawEntityRangeInterruptibly(
      document.registry(), pathEntities.front(), pathEntities.back(), viewport, Transform2d(),
      [&]() { return drawPathCount >= 1; });

  EXPECT_FALSE(completed);
  EXPECT_EQ(drawPathCount, 1)
      << "cancellation must release the document between shapes instead of after the full range";
}

TEST_F(RendererDriverTest, InterruptibleDocumentRedrawIgnoresFeImageShadowSentinels) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="filter">
        <feImage href="#source" />
      </filter>
      <rect id="source" x="3" y="3" width="10" height="10" fill="green" />
    </defs>
    <rect x="1" y="1" width="16" height="16" fill="red" filter="url(#filter)" />
  )svg",
                                      Vector2i(20, 20));

  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([]() {
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, takeSnapshot())
        .WillByDefault(::testing::Return(MockRendererInterface::makeDummyBitmap()));
    return offscreen;
  });

  int drawPathCount = 0;
  EXPECT_CALL(renderer, beginFrame(_)).Times(2);
  EXPECT_CALL(renderer, endFrame()).Times(2);
  EXPECT_CALL(renderer, drawPath(_, _)).WillRepeatedly([&](const PathShape&, const StrokeParams&) {
    ++drawPathCount;
  });

  RenderViewport viewport;
  viewport.size = Vector2d(20, 20);
  viewport.devicePixelRatio = 1.0;
  const auto neverCancel = []() { return false; };

  ASSERT_TRUE(driver.drawInterruptibly(document, viewport, Transform2d(), neverCancel));
  const int firstDrawPathCount = drawPathCount;
  ASSERT_GT(firstDrawPathCount, 0);

  drawPathCount = 0;
  EXPECT_TRUE(driver.drawInterruptibly(document, viewport, Transform2d(), neverCancel));
  EXPECT_EQ(drawPathCount, firstDrawPathCount)
      << "a lingering OffscreenFeImage shadow must not become the interruptible range sentinel";
}

TEST_F(RendererDriverTest, FilterPreparationStopsAtAggregateGraphLimit) {
  std::string svg = R"svg(<defs><filter id="f"><feFlood/></filter></defs>)svg";
  for (std::size_t i = 0; i < RendererDriver::kMaximumPreparedFilterGraphs + 1; ++i) {
    svg += R"svg(<rect width="1" height="1" filter="url(#f)"/>)svg";
  }
  SVGDocument document = makeDocument(svg, Vector2i(1, 1));
  RendererDriver::SecurityStats stats;
  RendererDriver boundedDriver(renderer, /*verbose=*/false, &stats);

  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .Times(static_cast<int>(RendererDriver::kMaximumPreparedFilterGraphs));
  boundedDriver.draw(document);

  EXPECT_TRUE(stats.filterPreparationRejected);
  EXPECT_EQ(stats.filterPreparationAttempts, RendererDriver::kMaximumPreparedFilterGraphs);
  EXPECT_EQ(stats.preparedFilterGraphs, RendererDriver::kMaximumPreparedFilterGraphs);
  EXPECT_EQ(stats.preparedFilterNodes, RendererDriver::kMaximumPreparedFilterGraphs);
}

TEST_F(RendererDriverTest, PreparedFragmentImageKeepsFamilyReservationWithSharedPixels) {
  // The fragment raster covers the feImage subregion; pin it to the 1x1 canvas so the reservation
  // matches the mock's 1x1 snapshot.
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="filter" x="0" y="0" width="1" height="1"><feImage href="#source"/></filter>
      <rect id="source" width="1" height="1" fill="red"/>
    </defs>
    <rect width="1" height="1" filter="url(#filter)"/>
  )svg",
                                      Vector2i(1, 1));
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>();
  document.registry().ctx().emplace<components::ComputedFilterResourceBudget>(family);

  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([]() {
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, takeSnapshot())
        .WillByDefault(::testing::Return(MockRendererInterface::makeDummyBitmap()));
    return offscreen;
  });

  std::shared_ptr<const std::vector<uint8_t>> retainedPixels;
  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .WillOnce([&](const components::FilterGraph& graph, const std::optional<Box2d>&) {
        ASSERT_THAT(graph.nodes, SizeIs(1));
        const auto* image =
            std::get_if<components::filter_primitive::Image>(&graph.nodes[0].primitive);
        ASSERT_NE(image, nullptr);
        ASSERT_THAT(image->imageData, testing::NotNull());
        retainedPixels = image->imageData;
      });

  RendererFilterPreparationBudget cache;
  ON_CALL(renderer, filterPreparationBudget()).WillByDefault(::testing::Return(&cache));
  RendererDriver::SecurityStats stats;
  RendererDriver boundedDriver(renderer, /*verbose=*/false, &stats);
  boundedDriver.draw(document);

  ASSERT_THAT(retainedPixels, testing::NotNull());
  const std::size_t pixelBytes = retainedPixels->size();
  EXPECT_EQ(stats.preparedFilterImageBytes, pixelBytes);
  EXPECT_EQ(stats.preparedFilterMaterializationBytes, pixelBytes * 2u);
  const std::size_t retainedWithPixels =
      family->retainedBytes(components::DocumentResourceFamilyBudget::Kind::ComputedFilter);
  ASSERT_EQ(cache.cachedImageBytes(), pixelBytes);
  cache.setCachedImageLimitForTesting(0);
  EXPECT_EQ(cache.cachedImageBytes(), 0u);
  EXPECT_EQ(family->retainedBytes(components::DocumentResourceFamilyBudget::Kind::ComputedFilter),
            retainedWithPixels)
      << "eviction must not release pixels still held by a consumer";
  retainedPixels.reset();
  const std::size_t retainedWithoutPixels =
      family->retainedBytes(components::DocumentResourceFamilyBudget::Kind::ComputedFilter);
  EXPECT_EQ(retainedWithPixels, retainedWithoutPixels + pixelBytes);
}

/// A texture snapshot standing in for a GPU backend's, with a chosen extent and alpha type.
class FakeTextureSnapshot final : public RendererTextureSnapshot {
public:
  /// @param dimensions Reported extent. @param alphaType Reported alpha interpretation.
  FakeTextureSnapshot(Vector2i dimensions, AlphaType alphaType)
      : dimensions_(dimensions), alphaType_(alphaType) {}

  [[nodiscard]] Vector2i dimensions() const override { return dimensions_; }
  [[nodiscard]] AlphaType alphaType() const override { return alphaType_; }

private:
  Vector2i dimensions_;
  AlphaType alphaType_;
};

/// A 1x1 element filtered by an feImage of a 1x1 fragment, so the fragment's raster window is the
/// single canvas pixel.
constexpr std::string_view kOnePixelFragmentImageSvg = R"svg(
    <defs>
      <filter id="filter" x="0" y="0" width="1" height="1"><feImage href="#source"/></filter>
      <rect id="source" width="1" height="1" fill="red"/>
    </defs>
    <rect width="1" height="1" filter="url(#filter)"/>
  )svg";

/// The feImage primitive of the single prepared graph \p graph, or null.
const components::filter_primitive::Image* SingleImagePrimitive(
    const components::FilterGraph& graph) {
  return graph.nodes.size() == 1
             ? std::get_if<components::filter_primitive::Image>(&graph.nodes[0].primitive)
             : nullptr;
}

/// A host that composites texture snapshots keeps the fragment raster as the offscreen's texture,
/// reads nothing back, and charges the texture's bytes to the frame's preparation budget and to the
/// document's computed-filter budget for as long as the texture is held.
TEST_F(RendererDriverTest, TextureCompositingHostKeepsTheFragmentRasterOnTheGpu) {
  SVGDocument document = makeDocument(kOnePixelFragmentImageSvg, Vector2i(1, 1));
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>();
  document.registry().ctx().emplace<components::ComputedFilterResourceBudget>(family);

  ON_CALL(renderer, requiresTextureSnapshotPresentation()).WillByDefault(::testing::Return(true));
  ASSERT_THAT(renderer.supportsTextureSnapshotCompositing(), testing::IsTrue())
      << "Premise: the host composites texture snapshots";
  const auto texture =
      std::make_shared<const FakeTextureSnapshot>(Vector2i(1, 1), AlphaType::Premultiplied);
  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([&]() {
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    EXPECT_CALL(*offscreen, takeSnapshot()).Times(0);
    EXPECT_CALL(*offscreen, takeSnapshotInterruptibly(_)).Times(0);
    EXPECT_CALL(*offscreen, takeTextureSnapshot()).WillOnce(::testing::Return(texture));
    return offscreen;
  });

  std::shared_ptr<const RendererTextureSnapshot> retainedTexture;
  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .WillOnce([&](const components::FilterGraph& graph, const std::optional<Box2d>&) {
        const components::filter_primitive::Image* image = SingleImagePrimitive(graph);
        ASSERT_THAT(image, testing::NotNull());
        EXPECT_THAT(image->imageData, testing::IsNull());
        EXPECT_THAT(image->imageTexture.get(), Eq(texture.get()));
        EXPECT_THAT(
            *image,
            AllOf(Field("imageWidth", &components::filter_primitive::Image::imageWidth, 1),
                  Field("imageHeight", &components::filter_primitive::Image::imageHeight, 1)));
        retainedTexture = image->imageTexture;
      });

  RendererFilterPreparationBudget cache;
  ON_CALL(renderer, filterPreparationBudget()).WillByDefault(::testing::Return(&cache));
  RendererDriver::SecurityStats stats;
  RendererDriver boundedDriver(renderer, /*verbose=*/false, &stats);
  boundedDriver.draw(document);

  ASSERT_THAT(retainedTexture, testing::NotNull());
  constexpr std::size_t kTextureBytes = 4;
  EXPECT_THAT(stats.preparedFilterImageBytes, Eq(kTextureBytes));
  EXPECT_THAT(stats.preparedFilterMaterializationBytes, Eq(kTextureBytes * 2u));
  const std::size_t retainedWithTexture =
      family->retainedBytes(components::DocumentResourceFamilyBudget::Kind::ComputedFilter);
  ASSERT_EQ(cache.cachedImageBytes(), kTextureBytes);
  retainedTexture.reset();
  EXPECT_EQ(family->retainedBytes(components::DocumentResourceFamilyBudget::Kind::ComputedFilter),
            retainedWithTexture)
      << "the cache still owns the texture after the caller releases it";
  cache.setCachedImageLimitForTesting(0);
  EXPECT_EQ(cache.cachedImageBytes(), 0u);
  EXPECT_THAT(family->retainedBytes(components::DocumentResourceFamilyBudget::Kind::ComputedFilter),
              Eq(retainedWithTexture - kTextureBytes))
      << "the texture's charge must last exactly as long as the texture is held";
}

/// Retained computed-filter bytes of \p svg once drawn on a host that keeps no prepared image: the
/// structure its filters charge, with no raster.
std::size_t FilterStructureBytes(std::string_view svg) {
  SVGDocument document = instantiateSubtree(svg, parser::SVGParser::Options(), Vector2i(1, 1));
  ::testing::NiceMock<MockRendererInterface> host;
  RendererDriver(host).draw(document);
  return document.registry().ctx().get<components::ComputedFilterResourceBudget>().retainedBytes();
}

/// A capture a texture-compositing host cannot use leaves the image empty, so it paints
/// transparent, and is never read back to the CPU instead.
TEST_F(RendererDriverTest, TextureCompositingHostLeavesAnUnusableCaptureEmpty) {
  constexpr std::size_t kUnlimited = components::ComputedFilterResourceBudget::kMaximumBytes;
  // Admits the filter's structure and three bytes more, one short of the 1x1 raster.
  const std::size_t oneByteShort = FilterStructureBytes(kOnePixelFragmentImageSvg) + 3;
  struct Case {
    std::string_view name;
    std::shared_ptr<const RendererTextureSnapshot> texture;
    std::size_t budgetBytes;
  };
  const std::array<Case, 4> cases = {{
      {"failed_capture", nullptr, kUnlimited},
      {"straight_alpha",
       std::make_shared<const FakeTextureSnapshot>(Vector2i(1, 1), AlphaType::Unpremultiplied),
       kUnlimited},
      {"larger_than_reserved",
       std::make_shared<const FakeTextureSnapshot>(Vector2i(2, 2), AlphaType::Premultiplied),
       kUnlimited},
      {"over_the_document_budget",
       std::make_shared<const FakeTextureSnapshot>(Vector2i(1, 1), AlphaType::Premultiplied),
       oneByteShort},
  }};
  for (const Case& test : cases) {
    SCOPED_TRACE(test.name);
    SVGDocument document = makeDocument(kOnePixelFragmentImageSvg, Vector2i(1, 1));
    document.registry().ctx().emplace<components::ComputedFilterResourceBudget>(
        nullptr,
        components::ComputedFilterResourceBudget::Limits{.maximumBytes = test.budgetBytes});
    ::testing::NiceMock<MockRendererInterface> host;
    ON_CALL(host, requiresTextureSnapshotPresentation()).WillByDefault(::testing::Return(true));
    ON_CALL(host, createOffscreenInstance()).WillByDefault([&]() {
      auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
      EXPECT_CALL(*offscreen, takeSnapshot()).Times(0);
      EXPECT_CALL(*offscreen, takeSnapshotInterruptibly(_)).Times(0);
      EXPECT_CALL(*offscreen, takeTextureSnapshot()).WillOnce(::testing::Return(test.texture));
      return offscreen;
    });
    EXPECT_CALL(host, pushFilterLayer(_, _))
        .WillOnce([](const components::FilterGraph& graph, const std::optional<Box2d>&) {
          const components::filter_primitive::Image* image = SingleImagePrimitive(graph);
          ASSERT_THAT(image, testing::NotNull());
          EXPECT_THAT(image->imageTexture, testing::IsNull());
          EXPECT_THAT(image->imageData, testing::IsNull());
        });
    RendererDriver hostDriver(host);
    hostDriver.draw(document);
  }
}

TEST_F(RendererDriverTest, PreparedFeImageCacheReusesAndInvalidatesSoftwareRaster) {
  SVGDocument document = makeDocument(kOnePixelFragmentImageSvg, Vector2i(1, 1));
  RendererFilterPreparationBudget budget;
  ON_CALL(renderer, filterPreparationBudget()).WillByDefault(testing::Return(&budget));
  int offscreenRenders = 0;
  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([&]() {
    ++offscreenRenders;
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, takeSnapshot())
        .WillByDefault(testing::Return(MockRendererInterface::makeDummyBitmap()));
    return offscreen;
  });
  RendererDriver cachedDriver(renderer);

  cachedDriver.draw(document);
  EXPECT_THAT(offscreenRenders, Eq(1));
  cachedDriver.draw(document);
  EXPECT_THAT(offscreenRenders, Eq(1)) << "an unchanged draw must reuse the prepared pixels";

  std::optional<SVGElement> source = document.querySelector("#source");
  ASSERT_THAT(source, testing::Optional(testing::_));
  source->setAttribute("fill", "blue");
  cachedDriver.draw(document);
  EXPECT_THAT(offscreenRenders, Eq(2)) << "a source edit must invalidate the prepared pixels";

  document.setCanvasSize(2, 2);
  cachedDriver.draw(document);
  EXPECT_THAT(offscreenRenders, Eq(3)) << "a changed raster scale must invalidate the cache";
  cachedDriver.draw(document);
  EXPECT_THAT(offscreenRenders, Eq(3));

  auto& documentBudget = document.registry().ctx().get<components::ComputedFilterResourceBudget>();
  const std::size_t retainedWithCache = documentBudget.retainedBytes();
  budget.setCachedImageLimitForTesting(0);
  EXPECT_THAT(budget.cachedImageBytes(), Eq(0u));
  SVGDocument cleanDocument = makeDocument(R"svg(<rect width="1" height="1"/>)svg", Vector2i(1, 1));
  cachedDriver.draw(cleanDocument);
  EXPECT_THAT(documentBudget.retainedBytes(), Eq(retainedWithCache - 4u))
      << "pressure eviction must release the cached raster's document-family charge";
}

TEST_F(RendererDriverTest, PreparedSvgFeImageCacheTracksReferencedDocumentRevision) {
  SVGDocument document = makeDocument(R"svg(
    <defs><filter id="filter"><feImage id="image" href="external.svg"/></filter></defs>
    <rect width="1" height="1" filter="url(#filter)"/>
  )svg",
                                      Vector2i(1, 1));
  SVGDocument referenced =
      makeDocument(R"svg(<rect id="source" width="1" height="1" fill="red"/>)svg", Vector2i(1, 1));
  const std::optional<SVGElement> image = document.querySelector("#image");
  ASSERT_THAT(image, testing::Optional(testing::_));
  image->entityHandle().emplace<components::LoadedSVGImageComponent>(referenced.handle());

  RendererFilterPreparationBudget budget;
  ON_CALL(renderer, filterPreparationBudget()).WillByDefault(testing::Return(&budget));
  int offscreenRenders = 0;
  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([&]() {
    ++offscreenRenders;
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, takeSnapshot())
        .WillByDefault(testing::Return(MockRendererInterface::makeDummyBitmap()));
    return offscreen;
  });
  RendererDriver cachedDriver(renderer);

  cachedDriver.draw(document);
  cachedDriver.draw(document);
  ASSERT_THAT(offscreenRenders, Eq(1));
  std::optional<SVGElement> source = referenced.querySelector("#source");
  ASSERT_THAT(source, testing::Optional(testing::_));
  source->setAttribute("fill", "blue");
  cachedDriver.draw(document);
  EXPECT_THAT(offscreenRenders, Eq(2));
  cachedDriver.draw(document);
  EXPECT_THAT(offscreenRenders, Eq(2));
}

TEST_F(RendererDriverTest, PreparedSvgFeImageUsesTheRevisionObservedAtLookupAndDraw) {
  SVGDocument document = makeDocument(R"svg(
    <defs><filter id="filter"><feImage id="image" href="external.svg"/></filter></defs>
    <rect width="1" height="1" filter="url(#filter)"/>
  )svg",
                                      Vector2i(1, 1));
  SVGDocument referenced =
      makeDocument(R"svg(<rect id="source" width="1" height="1" fill="red"/>)svg", Vector2i(1, 1));
  auto source = referenced.querySelector("#source");
  ASSERT_THAT(source, testing::Optional(testing::_));
  referenced.setThreadingMode(ThreadingMode::ConcurrentDom);
  const auto image = document.querySelector("#image");
  ASSERT_THAT(image, testing::Optional(testing::_));
  image->entityHandle().emplace<components::LoadedSVGImageComponent>(referenced.handle());

  RendererFilterPreparationBudget budget;
  ON_CALL(renderer, filterPreparationBudget()).WillByDefault(testing::Return(&budget));
  // These backend boundaries let an edit land deterministically before lookup or before
  // rendering on a miss. Neither callback should run under the referenced document's lock.
  bool editAtLookup = false;
  bool editAtAllocation = false;
  int offscreenRenders = 0;
  ON_CALL(renderer, requiresTextureSnapshotPresentation()).WillByDefault([&]() {
    if (editAtLookup) {
      EXPECT_THAT(referenced.handle()->currentThreadHasWriteAccess(), testing::IsFalse());
      editAtLookup = false;
      source->setAttribute("fill", "blue");
    }
    return false;
  });
  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([&]() {
    ++offscreenRenders;
    if (editAtAllocation) {
      EXPECT_THAT(referenced.handle()->currentThreadHasWriteAccess(), testing::IsFalse());
      editAtAllocation = false;
      source->setAttribute("fill", "orange");
    }
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, takeSnapshot())
        .WillByDefault(testing::Return(MockRendererInterface::makeDummyBitmap()));
    return offscreen;
  });
  RendererDriver cachedDriver(renderer);
  cachedDriver.draw(document);
  cachedDriver.draw(document);
  ASSERT_EQ(offscreenRenders, 1);

  editAtLookup = true;
  cachedDriver.draw(document);
  EXPECT_THAT(editAtLookup, testing::IsFalse());
  EXPECT_EQ(offscreenRenders, 2) << "an edit before lookup must invalidate the warm raster";

  source->setAttribute("fill", "green");
  editAtAllocation = true;
  cachedDriver.draw(document);
  ASSERT_THAT(editAtAllocation, testing::IsFalse());
  const int afterEdit = offscreenRenders;
  cachedDriver.draw(document);
  EXPECT_EQ(offscreenRenders, afterEdit)
      << "the rendered raster must be keyed by the revision drawn after allocation";
}

TEST_F(RendererDriverTest, PreparedSvgFeImageReusesDistinctOccurrenceViewports) {
  SVGDocument referenced = makeDocument(R"svg(<rect id="source" width="100%" height="100%"/>)svg");
  referenced.svgElement().removeAttribute("width");
  referenced.svgElement().removeAttribute("height");
  const auto host = [&](int extent) {
    SVGDocument document = makeDocument(R"svg(
      <defs><filter id="f" x="0" y="0" width="1" height="1">
        <feImage id="image" href="external.svg"/>
      </filter></defs>
      <rect width="100%" height="100%" filter="url(#f)"/>
    )svg",
                                        Vector2i(extent, extent));
    auto image = document.querySelector("#image");
    EXPECT_THAT(image, testing::Optional(testing::_));
    if (image) {
      image->entityHandle().emplace<components::LoadedSVGImageComponent>(referenced.handle());
    }
    return document;
  };
  SVGDocument small = host(1);
  SVGDocument large = host(2);
  RendererFilterPreparationBudget budget;
  ON_CALL(renderer, filterPreparationBudget()).WillByDefault(testing::Return(&budget));
  std::vector<int> widths;
  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([&]() {
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, beginFrame(_)).WillByDefault([&](const RenderViewport& viewport) {
      widths.push_back(static_cast<int>(viewport.size.x));
    });
    ON_CALL(*offscreen, takeSnapshot()).WillByDefault([&]() {
      RendererBitmap result;
      result.dimensions = Vector2i(widths.back(), widths.back());
      result.rowBytes = static_cast<std::size_t>(widths.back()) * 4;
      result.pixels.assign(result.rowBytes * widths.back(), 255);
      return result;
    });
    return offscreen;
  });
  RendererDriver cachedDriver(renderer);
  cachedDriver.draw(small);
  cachedDriver.draw(large);
  ASSERT_THAT(widths, testing::ElementsAre(1, 2));
  cachedDriver.draw(small);
  cachedDriver.draw(large);
  EXPECT_THAT(widths, testing::ElementsAre(1, 2))
      << "renderer-driven viewport changes must not invalidate the other occurrence";
  auto source = referenced.querySelector("#source");
  ASSERT_THAT(source, testing::Optional(testing::_));
  source->setAttribute("fill", "red");
  cachedDriver.draw(small);
  cachedDriver.draw(large);
  EXPECT_THAT(widths, testing::ElementsAre(1, 2, 1, 2));
}

TEST_F(RendererDriverTest, PreparedSvgFeImageCacheDeclinesMutableNestedDocument) {
  SVGDocument document = makeDocument(R"svg(
    <defs><filter id="filter"><feImage id="image" href="outer.svg"/></filter></defs>
    <rect width="1" height="1" filter="url(#filter)"/>
  )svg",
                                      Vector2i(1, 1));
  SVGDocument outer = makeDocument(
      R"svg(<image id="nested" href="child.svg" width="1" height="1"/>)svg", Vector2i(1, 1));
  SVGDocument child =
      makeDocument(R"svg(<rect id="leaf" width="1" height="1" fill="red"/>)svg", Vector2i(1, 1));
  const std::optional<SVGElement> image = document.querySelector("#image");
  const std::optional<SVGElement> nested = outer.querySelector("#nested");
  ASSERT_THAT(image, testing::Optional(testing::_));
  ASSERT_THAT(nested, testing::Optional(testing::_));
  image->entityHandle().emplace<components::LoadedSVGImageComponent>(outer.handle());
  nested->entityHandle().emplace<components::LoadedSVGImageComponent>(child.handle());

  RendererFilterPreparationBudget budget;
  ON_CALL(renderer, filterPreparationBudget()).WillByDefault(testing::Return(&budget));
  int offscreenRenders = 0;
  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([&]() {
    ++offscreenRenders;
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, takeSnapshot())
        .WillByDefault(testing::Return(MockRendererInterface::makeDummyBitmap()));
    return offscreen;
  });
  RendererDriver cachedDriver(renderer);

  cachedDriver.draw(document);
  cachedDriver.draw(document);
  ASSERT_THAT(offscreenRenders, Eq(2))
      << "an outer raster with a nested document must not enter the cache";
  std::optional<SVGElement> leaf = child.querySelector("#leaf");
  ASSERT_THAT(leaf, testing::Optional(testing::_));
  leaf->setAttribute("fill", "blue");
  cachedDriver.draw(document);
  EXPECT_THAT(offscreenRenders, Eq(3))
      << "the nested source edit must reach a new prepared outer image";
  cachedDriver.draw(document);
  EXPECT_THAT(offscreenRenders, Eq(4));
}

TEST_F(RendererDriverTest, PreparedSvgFeImageCacheDeclinesCachedNestedFeImage) {
  SVGDocument document = makeDocument(R"svg(
    <defs><filter id="filter"><feImage id="outer-image" href="outer.svg"/></filter></defs>
    <rect width="1" height="1" filter="url(#filter)"/>
  )svg",
                                      Vector2i(1, 1));
  SVGDocument outer = makeDocument(R"svg(
    <defs><filter id="nested-filter"><feImage id="nested-image" href="child.svg"/></filter></defs>
    <rect width="1" height="1" filter="url(#nested-filter)"/>
  )svg",
                                   Vector2i(1, 1));
  SVGDocument child =
      makeDocument(R"svg(<rect width="1" height="1" fill="red"/>)svg", Vector2i(1, 1));
  const std::optional<SVGElement> outerImage = document.querySelector("#outer-image");
  const std::optional<SVGElement> nestedImage = outer.querySelector("#nested-image");
  ASSERT_THAT(outerImage, testing::Optional(testing::_));
  ASSERT_THAT(nestedImage, testing::Optional(testing::_));
  outerImage->entityHandle().emplace<components::LoadedSVGImageComponent>(outer.handle());
  nestedImage->entityHandle().emplace<components::LoadedSVGImageComponent>(child.handle());

  RendererFilterPreparationBudget budget;
  ON_CALL(renderer, filterPreparationBudget()).WillByDefault(testing::Return(&budget));
  int outerRenders = 0;
  int innerRenders = 0;
  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([&]() {
    ++outerRenders;
    auto outerRenderer = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    ON_CALL(*outerRenderer, takeSnapshot())
        .WillByDefault(testing::Return(MockRendererInterface::makeDummyBitmap()));
    ON_CALL(*outerRenderer, createOffscreenInstance()).WillByDefault([&]() {
      ++innerRenders;
      auto innerRenderer = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
      ON_CALL(*innerRenderer, takeSnapshot())
          .WillByDefault(testing::Return(MockRendererInterface::makeDummyBitmap()));
      return innerRenderer;
    });
    return outerRenderer;
  });
  RendererDriver cachedDriver(renderer);

  cachedDriver.draw(document);
  EXPECT_THAT(outerRenders, Eq(1));
  EXPECT_THAT(innerRenders, Eq(1));
  cachedDriver.draw(document);
  EXPECT_THAT(outerRenders, Eq(2));
  EXPECT_THAT(innerRenders, Eq(1)) << "the directly referenced nested raster remains cacheable";
  cachedDriver.draw(document);
  EXPECT_THAT(outerRenders, Eq(3))
      << "a cached nested hit must still keep its outer raster out of the cache";
  EXPECT_THAT(innerRenders, Eq(1));
}

TEST_F(RendererDriverTest, CancelledNestedDrawDoesNotPublishPreparedFeImageCacheEntries) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <rect id="inner" width="1" height="1" fill="red"/>
      <filter id="innerFilter" x="0" y="0" width="1" height="1">
        <feImage href="#inner"/>
      </filter>
      <g id="outer"><rect width="1" height="1" filter="url(#innerFilter)"/></g>
      <filter id="outerFilter" x="0" y="0" width="1" height="1">
        <feImage href="#outer"/>
      </filter>
    </defs>
    <rect width="1" height="1" filter="url(#outerFilter)"/>
  )svg",
                                      Vector2i(1, 1));
  RendererFilterPreparationBudget budget;
  ON_CALL(renderer, filterPreparationBudget()).WillByDefault(testing::Return(&budget));
  int offscreenRenders = 0;
  const auto createOffscreen = [&]() {
    ++offscreenRenders;
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, takeSnapshot())
        .WillByDefault(testing::Return(MockRendererInterface::makeDummyBitmap()));
    return offscreen;
  };
  // The outer fragment needs a second offscreen target to prepare its nested image.
  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([&]() {
    auto outer = createOffscreen();
    ON_CALL(*outer, createOffscreenInstance()).WillByDefault(createOffscreen);
    return outer;
  });
  RendererDriver cachedDriver(renderer);
  const RenderViewport viewport{.size = Vector2d(1, 1), .devicePixelRatio = 1.0};

  for (int attempt = 1; attempt <= 2; ++attempt) {
    SCOPED_TRACE(attempt);
    const int before = offscreenRenders;
    EXPECT_THAT(cachedDriver.drawInterruptibly(document, viewport, Transform2d(),
                                               [&] { return offscreenRenders > before; }),
                testing::IsFalse());
    EXPECT_THAT(offscreenRenders, Eq(before + 2));
    EXPECT_THAT(budget.cachedImageBytes(), Eq(0u))
        << "a cancelled root draw must discard entries staged by nested drivers";
  }

  cachedDriver.draw(document);
  EXPECT_THAT(offscreenRenders, Eq(6));
  EXPECT_THAT(budget.cachedImageBytes(), Eq(8u));
  cachedDriver.draw(document);
  EXPECT_THAT(offscreenRenders, Eq(6)) << "only a completed draw publishes the cache entries";
  EXPECT_THAT(budget.cachedImageBytes(), Eq(8u));
}

TEST(RendererFilterPreparationBudgetTest, PreparedImageCacheKeyIncludesTheMediaEnvironment) {
  const renderer_detail::RendererFilterImageCacheKey key{};
  renderer_detail::RendererFilterImageCacheKey otherViewport;
  otherViewport.media.viewportSize = Vector2d(100.0, 100.0);
  renderer_detail::RendererFilterImageCacheKey otherSettings;
  otherSettings.media.settings.resolution = 2.0;
  EXPECT_TRUE(key.matches(key));
  EXPECT_FALSE(key.matches(otherViewport));
  EXPECT_FALSE(key.matches(otherSettings));
}

TEST(RendererFilterPreparationBudgetTest, PreparedImageCacheEvictsUnderPressureAndDropsDeadDocs) {
  using renderer_detail::RendererFilterImageCacheKey;
  using renderer_detail::RendererFilterImageDocumentRevision;
  using renderer_detail::RendererFilterPreparedImage;
  using Access = RendererFilterPreparationBudgetTestAccess;
  RendererFilterPreparationBudget budget;
  budget.setCachedImageLimitForTesting(4);
  auto firstDocument = std::make_shared<int>(1);
  auto secondDocument = std::make_shared<int>(2);
  const auto makeKey = [](const std::shared_ptr<int>& document, std::uint64_t source) {
    RendererFilterImageDocumentRevision revision{
        .document = std::static_pointer_cast<const void>(document), .mutation = 1};
    return RendererFilterImageCacheKey{
        .host = revision, .source = revision, .sourceIdentity = source, .rasterSize = {1, 1}};
  };
  const auto prepared = [] {
    return RendererFilterPreparedImage{
        .pixels = std::make_shared<const std::vector<std::uint8_t>>(4, 0xff),
        .width = 1,
        .height = 1,
    };
  };
  const RendererFilterImageCacheKey first = makeKey(firstDocument, 1);
  const RendererFilterImageCacheKey second = makeKey(secondDocument, 2);

  Access::store(budget, first, prepared());
  ASSERT_THAT(Access::contains(budget, first), testing::IsTrue());
  Access::store(budget, second, prepared());
  EXPECT_THAT(Access::contains(budget, first), testing::IsFalse());
  ASSERT_THAT(Access::contains(budget, second), testing::IsTrue());
  EXPECT_THAT(budget.cachedImageBytes(), Eq(4u));

  std::thread destroyDocument(
      [document = std::move(secondDocument)]() mutable { document.reset(); });
  destroyDocument.join();
  budget.reset();
  EXPECT_THAT(budget.cachedImageBytes(), Eq(0u));
}

TEST_F(RendererDriverTest, LargeFeImageFragmentScalesRasterToFitPreparationBudget) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="filter" filterUnits="userSpaceOnUse" x="0" y="0" width="2048" height="2048">
        <feImage href="#source"/>
      </filter>
      <rect id="source" x="0" y="0" width="2048" height="2048" fill="green"/>
    </defs>
    <rect width="2048" height="2048" filter="url(#filter)"/>
  )svg",
                                      Vector2i(2048, 2048));

  Vector2d offscreenViewportSize = Vector2d::Zero();
  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([&]() {
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, beginFrame(_)).WillByDefault([&](const RenderViewport& viewport) {
      offscreenViewportSize = viewport.size;
    });
    ON_CALL(*offscreen, takeSnapshot()).WillByDefault([&]() {
      const Vector2i dims(static_cast<int>(offscreenViewportSize.x),
                          static_cast<int>(offscreenViewportSize.y));
      RendererBitmap bitmap;
      bitmap.dimensions = dims;
      bitmap.rowBytes = static_cast<std::size_t>(dims.x) * 4u;
      bitmap.pixels.assign(bitmap.rowBytes * static_cast<std::size_t>(dims.y), 0xff);
      return bitmap;
    });
    return offscreen;
  });

  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .WillOnce([](const components::FilterGraph& graph, const std::optional<Box2d>&) {
        const components::filter_primitive::Image* image = SingleImagePrimitive(graph);
        ASSERT_THAT(image, testing::NotNull());
        EXPECT_THAT(image->imageWidth, Eq(1024));
        EXPECT_THAT(image->imageHeight, Eq(1024));
        ASSERT_THAT(image->fragmentUserFromPixel, testing::Optional(testing::_));
        const Vector2d mappedCorner =
            image->fragmentUserFromPixel->transformPosition(Vector2d(1024.0, 1024.0));
        EXPECT_THAT(mappedCorner.x, testing::DoubleNear(2048.0, 1e-3));
        EXPECT_THAT(mappedCorner.y, testing::DoubleNear(2048.0, 1e-3));
      });

  RendererDriver::SecurityStats stats;
  RendererDriver boundedDriver(renderer, /*verbose=*/false, &stats);
  boundedDriver.draw(document);

  EXPECT_THAT(stats.filterPreparationRejected, testing::IsFalse());
  EXPECT_THAT(stats.preparedFilterImageBytes,
              Eq(RendererFilterPreparationBudget::kMaximumImageBytes));
}

TEST_F(RendererDriverTest, LargeFeImageExternalSvgScalesRasterToFitPreparationBudget) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="filter" filterUnits="userSpaceOnUse" x="0" y="0" width="2048" height="2048">
        <feImage href="data:image/svg+xml,%3Csvg xmlns=%22http://www.w3.org/2000/svg%22 viewBox=%220 0 100 100%22%3E%3Crect width=%22100%22 height=%22100%22 fill=%22blue%22/%3E%3C/svg%3E"
                 x="0" y="0" width="2048" height="2048"/>
      </filter>
    </defs>
    <rect width="2048" height="2048" filter="url(#filter)"/>
  )svg",
                                      Vector2i(2048, 2048));

  Vector2d offscreenViewportSize = Vector2d::Zero();
  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([&]() {
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    ON_CALL(*offscreen, beginFrame(_)).WillByDefault([&](const RenderViewport& viewport) {
      offscreenViewportSize = viewport.size;
    });
    ON_CALL(*offscreen, takeSnapshot()).WillByDefault([&]() {
      const Vector2i dims(static_cast<int>(offscreenViewportSize.x),
                          static_cast<int>(offscreenViewportSize.y));
      RendererBitmap bitmap;
      bitmap.dimensions = dims;
      bitmap.rowBytes = static_cast<std::size_t>(dims.x) * 4u;
      bitmap.pixels.assign(bitmap.rowBytes * static_cast<std::size_t>(dims.y), 0xff);
      return bitmap;
    });
    return offscreen;
  });

  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .WillOnce([](const components::FilterGraph& graph, const std::optional<Box2d>&) {
        const components::filter_primitive::Image* image = SingleImagePrimitive(graph);
        ASSERT_THAT(image, testing::NotNull());
        EXPECT_THAT(image->imageWidth, Eq(1024));
        EXPECT_THAT(image->imageHeight, Eq(1024));
      });

  RendererDriver::SecurityStats stats;
  RendererDriver boundedDriver(renderer, /*verbose=*/false, &stats);
  boundedDriver.draw(document);

  EXPECT_THAT(stats.filterPreparationRejected, testing::IsFalse());
  EXPECT_THAT(stats.preparedFilterImageBytes,
              Eq(RendererFilterPreparationBudget::kMaximumImageBytes));
}

TEST_F(RendererDriverTest, MultipleLargeFeImagesSharePreparationBudgetWithoutStarvation) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="filter" filterUnits="userSpaceOnUse" x="0" y="0" width="2048" height="2048">
        <feImage href="#source" result="a"/>
        <feImage href="data:image/svg+xml,%3Csvg xmlns=%22http://www.w3.org/2000/svg%22 viewBox=%220 0 100 100%22%3E%3Crect width=%22100%22 height=%22100%22 fill=%22blue%22/%3E%3C/svg%3E"
                 x="0" y="0" width="2048" height="2048" result="b"/>
        <feComposite in="b" in2="a" operator="over"/>
      </filter>
      <rect id="source" x="0" y="0" width="2048" height="2048" fill="green"/>
    </defs>
    <rect width="2048" height="2048" filter="url(#filter)"/>
  )svg",
                                      Vector2i(2048, 2048));

  ON_CALL(renderer, createOffscreenInstance()).WillByDefault([]() {
    auto offscreen = std::make_unique<::testing::NiceMock<MockRendererInterface>>();
    auto viewportSize = std::make_shared<Vector2d>(Vector2d::Zero());
    ON_CALL(*offscreen, beginFrame(_)).WillByDefault([viewportSize](const RenderViewport& vp) {
      *viewportSize = vp.size;
    });
    ON_CALL(*offscreen, takeSnapshot()).WillByDefault([viewportSize]() {
      const Vector2i dims(static_cast<int>(viewportSize->x), static_cast<int>(viewportSize->y));
      RendererBitmap bitmap;
      bitmap.dimensions = dims;
      bitmap.rowBytes = static_cast<std::size_t>(dims.x) * 4u;
      bitmap.pixels.assign(bitmap.rowBytes * static_cast<std::size_t>(dims.y), 0xff);
      return bitmap;
    });
    return offscreen;
  });

  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .WillOnce([](const components::FilterGraph& graph, const std::optional<Box2d>&) {
        ASSERT_THAT(graph.nodes, SizeIs(3));
        const auto* first =
            std::get_if<components::filter_primitive::Image>(&graph.nodes[0].primitive);
        const auto* second =
            std::get_if<components::filter_primitive::Image>(&graph.nodes[1].primitive);
        ASSERT_THAT(first, testing::NotNull());
        ASSERT_THAT(second, testing::NotNull());
        EXPECT_THAT(first->hasPreparedImage(), testing::IsTrue());
        EXPECT_THAT(second->hasPreparedImage(), testing::IsTrue());
        EXPECT_THAT(first->preparedImageBytes() + second->preparedImageBytes(),
                    testing::Le(RendererFilterPreparationBudget::kMaximumImageBytes));
      });

  RendererDriver::SecurityStats stats;
  RendererDriver boundedDriver(renderer, /*verbose=*/false, &stats);
  boundedDriver.draw(document);

  EXPECT_THAT(stats.filterPreparationRejected, testing::IsFalse());
  EXPECT_THAT(stats.preparedFilterImageBytes, testing::Gt(0u));
  EXPECT_THAT(stats.preparedFilterImageBytes,
              testing::Le(RendererFilterPreparationBudget::kMaximumImageBytes));
}

TEST_F(RendererDriverTest, DegenerateZeroSizeExternalSvgFeImageDoesNotPoisonFrameBudget) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="zero" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
        <feImage href="data:image/svg+xml,%3Csvg xmlns=%22http://www.w3.org/2000/svg%22 width=%220%22 height=%220%22/%3E"
                 x="0" y="0" width="0" height="0"/>
      </filter>
      <filter id="valid" filterUnits="userSpaceOnUse" x="0" y="0" width="16" height="16">
        <feFlood flood-color="green"/>
      </filter>
    </defs>
    <rect width="16" height="16" filter="url(#zero)"/>
    <rect width="16" height="16" filter="url(#valid)"/>
  )svg",
                                      Vector2i(16, 16));

  EXPECT_CALL(renderer, pushFilterLayer(_, _)).Times(2);

  RendererDriver::SecurityStats stats;
  RendererDriver boundedDriver(renderer, /*verbose=*/false, &stats);
  boundedDriver.draw(document);

  EXPECT_THAT(stats.filterPreparationRejected, testing::IsFalse());
  EXPECT_THAT(stats.preparedFilterImageBytes, Eq(0u));
}

TEST_F(RendererDriverTest, DrawEntityRangeConvertsCssFilterFunctionsToFilterGraph) {
  SVGDocument document = makeDocument(R"svg(
    <rect x="10" y="20" width="40" height="10" fill="red" />
  )svg",
                                      Vector2i(200, 100));

  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  ASSERT_FALSE(warnings.hasWarnings());

  Entity rectEntity = entt::null;
  for (auto view = document.registry().view<components::RenderingInstanceComponent>();
       const Entity entity : view) {
    const auto& instance = view.get<components::RenderingInstanceComponent>(entity);
    if (instance.dataHandle(document.registry()).all_of<components::ComputedPathComponent>()) {
      rectEntity = entity;
      break;
    }
  }

  ASSERT_TRUE(rectEntity != entt::null);

  auto& instance = document.registry().get<components::RenderingInstanceComponent>(rectEntity);
  auto& style = document.registry().get<components::ComputedStyleComponent>(rectEntity);
  ASSERT_THAT(style.properties(), testing::NotNull());

  // Stored records are immutable; the test replaces this one with a recolored copy.
  const css::Specificity inlineSpecificity = css::Specificity::FromABC(1, 0, 0);
  auto recolored = std::make_shared<components::ComputedStyle>(*style.style);
  recolored->properties.color.set(css::Color(css::RGBA(12, 34, 56, 255)), inlineSpecificity);
  style.style = std::move(recolored);

  FilterEffect::DropShadow shadow;
  shadow.offsetX = Lengthd(3.0, Lengthd::Unit::Px);
  shadow.offsetY = Lengthd(4.0, Lengthd::Unit::Px);
  shadow.stdDeviation = Lengthd(5.0, Lengthd::Unit::Px);
  shadow.color = css::Color(css::Color::CurrentColor{});

  instance.resolvedFilter = std::vector<FilterEffect>{
      FilterEffect(
          FilterEffect::Blur{Lengthd(2.0, Lengthd::Unit::Px), Lengthd(3.0, Lengthd::Unit::Px)}),
      FilterEffect(FilterEffect::HueRotate{90.0}),
      FilterEffect(FilterEffect::Brightness{1.25}),
      FilterEffect(FilterEffect::Contrast{0.5}),
      FilterEffect(FilterEffect::Grayscale{0.25}),
      FilterEffect(FilterEffect::Invert{0.2}),
      FilterEffect(FilterEffect::FilterOpacity{0.4}),
      FilterEffect(FilterEffect::Saturate{0.3}),
      FilterEffect(FilterEffect::Sepia{0.6}),
      FilterEffect(shadow),
  };

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));
  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .WillOnce([&](const components::FilterGraph& filterGraph,
                    const std::optional<Box2d>& filterRegion) {
        EXPECT_FALSE(filterRegion.has_value());
        EXPECT_EQ(filterGraph.colorInterpolationFilters, ColorInterpolationFilters::SRGB);
        ASSERT_EQ(filterGraph.nodes.size(), 10u);

        const auto* blur = std::get_if<components::filter_primitive::GaussianBlur>(
            &filterGraph.nodes[0].primitive);
        ASSERT_NE(blur, nullptr);
        EXPECT_DOUBLE_EQ(blur->stdDeviationX, 2.0);
        EXPECT_DOUBLE_EQ(blur->stdDeviationY, 3.0);

        const auto* hue =
            std::get_if<components::filter_primitive::ColorMatrix>(&filterGraph.nodes[1].primitive);
        ASSERT_NE(hue, nullptr);
        EXPECT_EQ(hue->type, components::filter_primitive::ColorMatrix::Type::HueRotate);
        EXPECT_THAT(hue->values, testing::ElementsAre(90.0));

        const auto* brightness = std::get_if<components::filter_primitive::ComponentTransfer>(
            &filterGraph.nodes[2].primitive);
        ASSERT_NE(brightness, nullptr);
        EXPECT_EQ(brightness->funcR.type,
                  components::filter_primitive::ComponentTransfer::FuncType::Linear);
        EXPECT_DOUBLE_EQ(brightness->funcR.slope, 1.25);
        EXPECT_DOUBLE_EQ(brightness->funcR.intercept, 0.0);

        const auto* contrast = std::get_if<components::filter_primitive::ComponentTransfer>(
            &filterGraph.nodes[3].primitive);
        ASSERT_NE(contrast, nullptr);
        EXPECT_DOUBLE_EQ(contrast->funcR.slope, 0.5);
        EXPECT_DOUBLE_EQ(contrast->funcR.intercept, 0.25);

        const auto* grayscale =
            std::get_if<components::filter_primitive::ColorMatrix>(&filterGraph.nodes[4].primitive);
        ASSERT_NE(grayscale, nullptr);
        EXPECT_EQ(grayscale->type, components::filter_primitive::ColorMatrix::Type::Saturate);
        EXPECT_THAT(grayscale->values, testing::ElementsAre(0.75));

        const auto* invert = std::get_if<components::filter_primitive::ComponentTransfer>(
            &filterGraph.nodes[5].primitive);
        ASSERT_NE(invert, nullptr);
        EXPECT_EQ(invert->funcR.type,
                  components::filter_primitive::ComponentTransfer::FuncType::Table);
        EXPECT_THAT(invert->funcR.tableValues, testing::ElementsAre(0.2, 0.8));

        const auto* filterOpacity = std::get_if<components::filter_primitive::ComponentTransfer>(
            &filterGraph.nodes[6].primitive);
        ASSERT_NE(filterOpacity, nullptr);
        EXPECT_DOUBLE_EQ(filterOpacity->funcA.slope, 0.4);
        EXPECT_DOUBLE_EQ(filterOpacity->funcA.intercept, 0.0);

        const auto* saturate =
            std::get_if<components::filter_primitive::ColorMatrix>(&filterGraph.nodes[7].primitive);
        ASSERT_NE(saturate, nullptr);
        EXPECT_EQ(saturate->type, components::filter_primitive::ColorMatrix::Type::Saturate);
        EXPECT_THAT(saturate->values, testing::ElementsAre(0.3));

        const auto* sepia =
            std::get_if<components::filter_primitive::ColorMatrix>(&filterGraph.nodes[8].primitive);
        ASSERT_NE(sepia, nullptr);
        EXPECT_EQ(sepia->type, components::filter_primitive::ColorMatrix::Type::Matrix);
        ASSERT_EQ(sepia->values.size(), 20u);

        const auto* dropShadow =
            std::get_if<components::filter_primitive::DropShadow>(&filterGraph.nodes[9].primitive);
        ASSERT_NE(dropShadow, nullptr);
        EXPECT_DOUBLE_EQ(dropShadow->dx, 3.0);
        EXPECT_DOUBLE_EQ(dropShadow->dy, 4.0);
        EXPECT_DOUBLE_EQ(dropShadow->stdDeviationX, 5.0);
        EXPECT_DOUBLE_EQ(dropShadow->stdDeviationY, 5.0);
        EXPECT_EQ(dropShadow->floodColor, css::Color(css::RGBA(12, 34, 56, 255)));
        EXPECT_DOUBLE_EQ(dropShadow->floodOpacity, 1.0);
      });
  EXPECT_CALL(renderer, popFilterLayer()).Times(1);

  RenderViewport viewport;
  viewport.size = Vector2d(200, 100);
  viewport.devicePixelRatio = 1.0;

  driver.drawEntityRange(document.registry(), rectEntity, rectEntity, viewport, Transform2d());
}

TEST_F(RendererDriverTest, DrawEntityRangeUsesResolvedFilterReferenceObjectBoundingBoxRegion) {
  SVGDocument document = makeDocument(R"svg(
    <rect x="10" y="20" width="40" height="10" fill="red" />
  )svg",
                                      Vector2i(200, 100));

  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  ASSERT_FALSE(warnings.hasWarnings());

  Entity rectEntity = entt::null;
  for (auto view = document.registry().view<components::RenderingInstanceComponent>();
       const Entity entity : view) {
    const auto& instance = view.get<components::RenderingInstanceComponent>(entity);
    if (instance.dataHandle(document.registry()).all_of<components::ComputedPathComponent>()) {
      rectEntity = entity;
      break;
    }
  }
  ASSERT_TRUE(rectEntity != entt::null);

  Entity filterEntity = document.registry().create();
  components::ComputedFilterComponent computedFilter;
  computedFilter.x = Lengthd(-0.25, Lengthd::Unit::None);
  computedFilter.y = Lengthd(-0.5, Lengthd::Unit::None);
  computedFilter.width = Lengthd(1.5, Lengthd::Unit::None);
  computedFilter.height = Lengthd(2.0, Lengthd::Unit::None);
  computedFilter.filterUnits = FilterUnits::ObjectBoundingBox;
  computedFilter.primitiveUnits = PrimitiveUnits::ObjectBoundingBox;
  computedFilter.filterGraph.primitiveUnits = PrimitiveUnits::ObjectBoundingBox;
  components::FilterNode blurNode;
  blurNode.primitive = components::filter_primitive::GaussianBlur{
      .stdDeviationX = 1.0,
      .stdDeviationY = 2.0,
  };
  blurNode.inputs.push_back(components::FilterInput{});
  computedFilter.filterGraph.nodes.push_back(std::move(blurNode));
  document.registry().emplace<components::ComputedFilterComponent>(filterEntity,
                                                                   std::move(computedFilter));

  auto& instance = document.registry().get<components::RenderingInstanceComponent>(rectEntity);
  instance.resolvedFilter = ResolvedReference{EntityHandle(document.registry(), filterEntity)};

  std::vector<Transform2d> transforms;
  const Transform2d baseTransform = Transform2d::Translate(Vector2d(3, 4));

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_))
      .Times(AtLeast(1))
      .WillRepeatedly([&](const Transform2d& transform) { transforms.push_back(transform); });
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));
  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .WillOnce([&](const components::FilterGraph& filterGraph,
                    const std::optional<Box2d>& filterRegion) {
        ASSERT_TRUE(filterRegion.has_value());
        EXPECT_NEAR(filterRegion->topLeft.x, 0.0, 1e-6);
        EXPECT_NEAR(filterRegion->topLeft.y, 15.0, 1e-6);
        EXPECT_NEAR(filterRegion->width(), 60.0, 1e-6);
        EXPECT_NEAR(filterRegion->height(), 20.0, 1e-6);

        ASSERT_TRUE(filterGraph.elementBoundingBox.has_value());
        EXPECT_NEAR(filterGraph.elementBoundingBox->topLeft.x, 10.0, 1e-6);
        EXPECT_NEAR(filterGraph.elementBoundingBox->topLeft.y, 20.0, 1e-6);
        EXPECT_NEAR(filterGraph.elementBoundingBox->width(), 40.0, 1e-6);
        EXPECT_NEAR(filterGraph.elementBoundingBox->height(), 10.0, 1e-6);
        EXPECT_NEAR(filterGraph.userToPixelScale.x, 1.0, 1e-6);
        EXPECT_NEAR(filterGraph.userToPixelScale.y, 1.0, 1e-6);
      });
  EXPECT_CALL(renderer, popFilterLayer()).Times(1);

  RenderViewport viewport;
  viewport.size = Vector2d(200, 100);
  viewport.devicePixelRatio = 1.0;

  driver.drawEntityRange(document.registry(), rectEntity, rectEntity, viewport, baseTransform);

  EXPECT_THAT(transforms, testing::Contains(TransformNear(baseTransform, 1e-6)));
}

TEST_F(RendererDriverTest, DrawPreservesDegenerateShapeObjectBoundingBoxForFilterPrimitives) {
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="offset" x="0" y="0" width="100" height="100"
              filterUnits="userSpaceOnUse" primitiveUnits="objectBoundingBox">
        <feOffset dx="0.5" />
      </filter>
    </defs>
    <line x1="10" y1="20" x2="50" y2="20" stroke="red" filter="url(#offset)" />
  )svg",
                                      Vector2i(100, 100));

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(1);
  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .WillOnce(
          [](const components::FilterGraph& filterGraph, const std::optional<Box2d>& filterRegion) {
            ASSERT_TRUE(filterRegion.has_value());
            EXPECT_EQ(*filterRegion, Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0));
            ASSERT_TRUE(filterGraph.elementBoundingBox.has_value());
            EXPECT_EQ(*filterGraph.elementBoundingBox, Box2d::FromXYWH(10.0, 20.0, 40.0, 0.0));
          });
  EXPECT_CALL(renderer, popFilterLayer()).Times(1);

  driver.draw(document);
}

TEST_F(RendererDriverTest, DrawConvertsTextClipChildrenToPlacedGlyphOutlines) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <clipPath id="clip" clip-rule="evenodd">
        <text x="20" y="80" font-family="Noto Sans" font-size="48">AB</text>
      </clipPath>
    </defs>
    <rect width="100" height="100" fill="green" clip-path="url(#clip)" />
  )svg",
                                      Vector2i(100, 100));

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(1);
  EXPECT_CALL(renderer, pushClip(_)).WillOnce([](const ResolvedClip& clip) {
    ASSERT_THAT(clip.clipPaths, SizeIs(2));
    for (const ClipPathShape& glyph : clip.clipPaths) {
      EXPECT_FALSE(glyph.path.empty());
      EXPECT_EQ(glyph.fillRule, FillRule::EvenOdd);
    }
  });
  EXPECT_CALL(renderer, popClip()).Times(1);

  driver.draw(document);
}

TEST_F(RendererDriverTest, DrawRejectsNestedClipOnTextChildWithoutLeakingLayerRecords) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <clipPath id="inner">
        <rect x="20" y="20" width="60" height="60" />
      </clipPath>
      <clipPath id="outer">
        <text x="20" y="80" font-family="Noto Sans" font-size="48"
              clip-path="url(#inner)">AB</text>
      </clipPath>
    </defs>
    <rect width="100" height="100" fill="green" clip-path="url(#outer)" />
  )svg",
                                      Vector2i(100, 100));

  EXPECT_CALL(renderer, pushClip(_)).WillOnce([](const ResolvedClip& clip) {
    ASSERT_THAT(clip.clipPaths, SizeIs(1));
    EXPECT_TRUE(clip.clipPaths.front().path.empty());
  });

  driver.draw(document);
}

TEST_F(RendererDriverTest, DrawUsesTextObjectBoundingBoxForClipPathUnits) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <clipPath id="clip" clipPathUnits="objectBoundingBox">
        <rect x="0.2" y="0.2" width="0.6" height="0.6" />
      </clipPath>
    </defs>
    <text x="100" y="100" text-anchor="middle" font-family="Noto Sans" font-size="64"
          clip-path="url(#clip)">Text</text>
  )svg",
                                      Vector2i(200, 200));

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _)).Times(1);
  EXPECT_CALL(renderer, pushClip(_)).WillOnce([](const ResolvedClip& clip) {
    EXPECT_FALSE(clip.clipPaths.empty());
    EXPECT_GT(std::abs(clip.clipPathUnitsTransform.data[0]), 1.0);
    EXPECT_GT(std::abs(clip.clipPathUnitsTransform.data[3]), 1.0);
  });
  EXPECT_CALL(renderer, popClip()).Times(1);

  driver.draw(document);
}

TEST_F(RendererDriverTest, DrawUsesTextObjectBoundingBoxForFilterRegion) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <defs>
      <filter id="flood" x="0" y="0" width="1" height="1"
              primitiveUnits="objectBoundingBox">
        <feFlood flood-color="green" />
      </filter>
    </defs>
    <text x="100" y="100" text-anchor="middle" font-family="Noto Sans" font-size="64"
          filter="url(#flood)">Text</text>
  )svg",
                                      Vector2i(200, 200));

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _)).Times(1);
  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .WillOnce(
          [](const components::FilterGraph& filterGraph, const std::optional<Box2d>& filterRegion) {
            ASSERT_TRUE(filterRegion.has_value());
            EXPECT_FALSE(filterRegion->isEmpty());
            ASSERT_TRUE(filterGraph.elementBoundingBox.has_value());
            EXPECT_EQ(*filterRegion, *filterGraph.elementBoundingBox);
            EXPECT_GT(filterRegion->width(), 100.0);
            EXPECT_GT(filterRegion->height(), 50.0);
          });
  EXPECT_CALL(renderer, popFilterLayer()).Times(1);

  driver.draw(document);
}

/// The span of \p text whose content is exactly \p spanText, or nullptr when no span matches.
/// A span whose range does not lie within its own text fails the test rather than reading out of
/// bounds, which `substr` would do by throwing in a build that has no exceptions.
const components::ComputedTextComponent::TextSpan* FindSpanWithText(
    const components::ComputedTextComponent& text, std::string_view spanText) {
  for (const auto& span : text.spans) {
    const std::string_view spanSource(span.text);
    if (span.start > span.end || span.end > spanSource.size()) {
      ADD_FAILURE() << "Span range [" << span.start << ", " << span.end << ") is outside its "
                    << spanSource.size() << "-byte text";
      continue;
    }

    if (spanSource.substr(span.start, span.end - span.start) == spanText) {
      return &span;
    }
  }

  return nullptr;
}

TEST_F(RendererDriverTest, TextOpacityIsOwnedByTheLayerOfTheElementThatDeclaresIt) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  struct Case {
    std::string_view name;
    std::string_view markup;
    /// Product of the `opacity` of every text content element below the element whose isolated
    /// layer paints the span.
    double spanOpacity;
    /// Opacity of every isolated layer the driver pushes, in push order.
    std::vector<double> layerOpacities;
  };

  const std::vector<Case> kCases = {
      {"text opacity",
       R"svg(<text x="10" y="60" font-family="sans-serif" font-size="48"
                   opacity="0.5">S</text>)svg",
       1.0,
       {0.5}},
      {"text opacity with span wrapper",
       R"svg(<text x="10" y="60" font-family="sans-serif" font-size="48" opacity="0.5">
              <tspan>S</tspan></text>)svg",
       1.0,
       {0.5}},
      {"nested span opacity",
       R"svg(<text x="10" y="60" font-family="sans-serif" font-size="48">
              <tspan opacity="0.5"><tspan opacity="0.5">S</tspan></tspan></text>)svg",
       0.25,
       {}},
      {"text opacity above span opacity",
       R"svg(<text x="10" y="60" font-family="sans-serif" font-size="48" opacity="0.5">
              <tspan opacity="0.5">S</tspan></text>)svg",
       0.5,
       {0.5}},
      {"span opacity with its own effect layer",
       R"svg(<defs><clipPath id="clip"><rect width="200" height="200"/></clipPath></defs>
             <text x="10" y="60" font-family="sans-serif" font-size="48">
              <tspan opacity="0.5" clip-path="url(#clip)">S</tspan></text>)svg",
       1.0,
       {0.5}},
  };

  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.name);

    ::testing::NiceMock<MockRendererInterface> caseRenderer;
    RendererDriver caseDriver{caseRenderer};
    SVGDocument document = makeDocument(testCase.markup, Vector2i(200, 200));

    std::vector<double> layerOpacities;
    std::optional<double> spanOpacity;
    ON_CALL(caseRenderer, pushIsolatedLayer(_, _)).WillByDefault([&](double opacity, MixBlendMode) {
      layerOpacities.push_back(opacity);
    });
    ON_CALL(caseRenderer, drawText(_, _, _))
        .WillByDefault(
            [&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
              if (const auto* span = FindSpanWithText(text, "S")) {
                spanOpacity = span->opacity;
              }
            });

    caseDriver.draw(document);

    EXPECT_THAT(spanOpacity, ::testing::Optional(::testing::DoubleEq(testCase.spanOpacity)));
    EXPECT_THAT(layerOpacities,
                ::testing::Pointwise(::testing::DoubleEq(), testCase.layerOpacities));
  }
}

TEST_F(RendererDriverTest, EffectSpansResolveStylesOncePerTextElement) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  std::string body =
      R"svg(<defs><clipPath id="clip"><rect width="200" height="200"/></clipPath></defs>
                         <text x="10" y="60" font-family="sans-serif" font-size="48">)svg";
  for (int span = 0; span < 12; ++span) {
    body += R"svg(<tspan clip-path="url(#clip)">S</tspan>)svg";
  }
  body += "</text>";
  SVGDocument document = makeDocument(body, Vector2i(200, 200));

  driver.draw(document);

  EXPECT_EQ(driver.textPreparationStatsForTesting().fullElementStylePasses, 1u);
  EXPECT_EQ(driver.textPreparationStatsForTesting().spanStyleVisits, 13u);
  driver.draw(document);
  EXPECT_EQ(driver.textPreparationStatsForTesting().fullElementStylePasses, 2u);
  EXPECT_EQ(driver.textPreparationStatsForTesting().spanStyleVisits, 26u);
}

TEST_F(RendererDriverTest, TextSpansShareOneFontFamilyListPerStyle) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // Each text node, and each empty child element, becomes a span, and every one of them takes the
  // text's font-family list, by inheritance for the children. The spans of the text element hold
  // one copy of that list between them, however many spans the text has. A tspan that sets its
  // own font-family keeps its own list.
  constexpr int kTextNodeCount = 200;
  constexpr std::size_t kFamilyCount = 1000;
  std::string content;
  for (int node = 0; node < kTextNodeCount; ++node) {
    content += "l<tspan/>";
  }
  content += R"svg(<tspan font-family="b">l</tspan>)svg";
  std::string families;
  for (std::size_t family = 0; family < kFamilyCount; ++family) {
    families += family == 0 ? "a" : ", a";
  }
  SVGDocument document = makeDocument(R"svg(<text x="10" y="60" font-size="12" font-family=")svg" +
                                          families + R"svg(">)svg" + content + "</text>",
                                      Vector2i(200, 200));

  std::size_t spanCount = 0;
  std::size_t retainedFamilyBytes = 0;
  std::vector<std::vector<RcString>> singleFamilyLists;
  ON_CALL(renderer, drawText(_, _, _))
      .WillByDefault([&](Registry&, const components::ComputedTextComponent& text,
                         const TextParams&) {
        std::vector<const RcString*> lists;
        for (const auto& span : text.spans) {
          ++spanCount;
          const std::span<const RcString> list = span.fontFamilyList();
          if (list.size() == 1) {
            singleFamilyLists.emplace_back(list.begin(), list.end());
          }
          if (!list.empty() && std::find(lists.begin(), lists.end(), list.data()) == lists.end()) {
            lists.push_back(list.data());
            retainedFamilyBytes += list.size_bytes();
          }
        }
      });

  driver.draw(document);

  ASSERT_GE(spanCount, static_cast<std::size_t>(kTextNodeCount));
  EXPECT_THAT(singleFamilyLists, testing::ElementsAre(testing::ElementsAre(RcString("b"))));
  EXPECT_EQ(retainedFamilyBytes, (kFamilyCount + 1) * sizeof(RcString));
}

TEST_F(RendererDriverTest, TextSpansShareOneResolvedDashListPerStyle) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // Each text node, and each empty child element, becomes a span, and every one of them takes the
  // text's dash list, by inheritance for the children. The spans hold one resolved copy of that
  // list between them, so the retained dash payload stays at one list however many spans the text
  // has.
  constexpr int kTextNodeCount = 200;
  constexpr std::size_t kDashCount = 1000;
  std::string content;
  for (int node = 0; node < kTextNodeCount; ++node) {
    content += "l<tspan/>";
  }
  std::string dashes;
  for (std::size_t dash = 0; dash < kDashCount; ++dash) {
    dashes += "1 ";
  }
  SVGDocument document = makeDocument(
      R"svg(<text x="10" y="60" font-family="sans-serif" font-size="12" stroke="black" stroke-dasharray=")svg" +
          dashes + R"svg(">)svg" + content + "</text>",
      Vector2i(200, 200));

  std::size_t spanCount = 0;
  std::size_t retainedDashBytes = 0;
  ON_CALL(renderer, drawText(_, _, _))
      .WillByDefault(
          [&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
            std::vector<const double*> lists;
            for (const auto& span : text.spans) {
              ++spanCount;
              const std::span<const double> lengths = span.strokeDashLengths();
              if (!lengths.empty() &&
                  std::find(lists.begin(), lists.end(), lengths.data()) == lists.end()) {
                lists.push_back(lengths.data());
                retainedDashBytes += lengths.size_bytes();
              }
            }
          });

  driver.draw(document);

  ASSERT_GE(spanCount, static_cast<std::size_t>(kTextNodeCount));
  EXPECT_EQ(retainedDashBytes, kDashCount * sizeof(double));
}

TEST_F(RendererDriverTest, FilteredTextSpansBoundObjectBoxWorkPerRoot) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  constexpr int kSpanCount = 16;
  std::string body = R"svg(
    <defs><filter id="f" filterUnits="objectBoundingBox"><feFlood/></filter></defs>
    <text x="10" y="60" font-family="sans-serif" font-size="20">)svg";
  for (int span = 0; span < kSpanCount; ++span) {
    body += R"svg(<tspan filter="url(#f)">S</tspan>)svg";
  }
  body += "</text>";
  SVGDocument document = makeDocument(body, Vector2i(400, 100));

  EXPECT_CALL(renderer, pushFilterLayer(_, _)).Times(kSpanCount);
  driver.draw(document);

  const auto& textEngine = document.registry().ctx().get<TextEngine>();
  EXPECT_EQ(textEngine.objectBoundingBoxSpanVisitsForTesting(),
            static_cast<std::size_t>(kSpanCount));
}

TEST_F(RendererDriverTest, NestedTextSpanObjectBoxesIncludeOnlyTheirSubtrees) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <text x="10" y="60" font-family="sans-serif" font-size="20"><tspan id="outer">A<tspan
      id="inner">B</tspan></tspan><tspan id="sibling" x="200">C</tspan><tspan
      id="empty"/></text>
  )svg",
                                      Vector2i(400, 100));

  driver.draw(document);

  const auto outerElement = document.querySelector("#outer");
  const auto innerElement = document.querySelector("#inner");
  const auto siblingElement = document.querySelector("#sibling");
  const auto emptyElement = document.querySelector("#empty");
  ASSERT_THAT(outerElement, ::testing::Optional(_));
  ASSERT_THAT(innerElement, ::testing::Optional(_));
  ASSERT_THAT(siblingElement, ::testing::Optional(_));
  ASSERT_THAT(emptyElement, ::testing::Optional(_));

  const auto& textEngine = document.registry().ctx().get<TextEngine>();
  const Box2d outer = textEngine.computedObjectBoundingBox(outerElement->unsafeEntityHandle());
  const Box2d inner = textEngine.computedObjectBoundingBox(innerElement->unsafeEntityHandle());
  const Box2d sibling = textEngine.computedObjectBoundingBox(siblingElement->unsafeEntityHandle());
  EXPECT_LT(outer.topLeft.x, inner.topLeft.x);
  EXPECT_EQ(outer.bottomRight.x, inner.bottomRight.x);
  EXPECT_LT(outer.bottomRight.x, sibling.topLeft.x);
  EXPECT_EQ(textEngine.computedObjectBoundingBox(emptyElement->unsafeEntityHandle()), Box2d());
}

TEST_F(RendererDriverTest, PatternFilledEffectSpansPreserveOuterTextPreparation) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  std::string body = R"svg(
    <defs>
      <pattern id="tile" width="8" height="8" patternUnits="userSpaceOnUse">
        <rect width="8" height="8" fill="red"/>
      </pattern>
      <clipPath id="clip"><rect width="200" height="200"/></clipPath>
    </defs>
    <text x="10" y="60" font-family="sans-serif" font-size="48" fill="url(#tile)">)svg";
  for (int span = 0; span < 12; ++span) {
    body += R"svg(<tspan clip-path="url(#clip)">S</tspan>)svg";
  }
  body += "</text>";
  SVGDocument document = makeDocument(body, Vector2i(200, 200));
  ON_CALL(renderer, beginPatternTile(_, _)).WillByDefault(::testing::Return(true));

  driver.draw(document);

  EXPECT_EQ(driver.textPreparationStatsForTesting().fullElementStylePasses, 1u);
  EXPECT_EQ(driver.textPreparationStatsForTesting().spanStyleVisits, 13u);
}

TEST_F(RendererDriverTest, FilterSpaceCaptureRequiresDeviceIndependentSource) {
  struct Scene {
    std::string_view child;
    bool eligible;
  };
  const std::array scenes{
      Scene{R"svg(<rect x="10" y="10" width="24" height="24" fill="blue"/>)svg", true},
      Scene{R"svg(<rect x="10" y="10" width="24" height="24" stroke-width="2" stroke="blue"
                       vector-effect="non-scaling-stroke"/>)svg",
            false},
      Scene{R"svg(<rect x="10" y="10" width="24" height="24" fill="blue" opacity="0.5"/>)svg",
            false},
  };
  for (const auto& scene : scenes) {
    SCOPED_TRACE(scene.child);
    SVGDocument document = makeDocument(std::string(R"svg(
          <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="100" height="100">
            <feGaussianBlur stdDeviation="2"/>
          </filter>
          <g transform="skewX(30)" filter="url(#f)">)svg") +
                                        std::string(scene.child) + "</g>");
    EXPECT_CALL(
        renderer,
        pushFilterLayer(
            testing::Field(&components::FilterGraph::canCaptureSourceInFilterSpace, scene.eligible),
            _));
    driver.draw(document);
    ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(&renderer));
  }
}

TEST_F(RendererDriverTest, NestedFilterOnlyBlocksTheEnclosingFilterSpaceCapture) {
  SVGDocument document = makeDocument(R"svg(
    <filter id="f" filterUnits="userSpaceOnUse" x="0" y="0" width="100" height="100">
      <feGaussianBlur stdDeviation="2"/>
    </filter>
    <g transform="skewX(30)" filter="url(#f)">
      <rect x="10" y="10" width="24" height="24" filter="url(#f)"/>
    </g>
    <rect x="40" y="10" width="24" height="24" transform="skewX(30)" filter="url(#f)"/>
  )svg");
  constexpr auto kEligible = &components::FilterGraph::canCaptureSourceInFilterSpace;
  const testing::InSequence order;
  EXPECT_CALL(renderer, pushFilterLayer(testing::Field(kEligible, false), _));
  EXPECT_CALL(renderer, pushFilterLayer(testing::Field(kEligible, true), _)).Times(2);
  driver.draw(document);
}

TEST_F(RendererDriverTest, DrawEntityRangePreservesReferencedFilterStages) {
  SVGDocument document = makeDocument(R"svg(
    <rect x="10" y="20" width="40" height="10" fill="red" />
  )svg",
                                      Vector2i(200, 100));

  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  ASSERT_FALSE(warnings.hasWarnings());

  Entity rectEntity = entt::null;
  for (auto view = document.registry().view<components::RenderingInstanceComponent>();
       const Entity entity : view) {
    const auto& instance = view.get<components::RenderingInstanceComponent>(entity);
    if (instance.dataHandle(document.registry()).all_of<components::ComputedPathComponent>()) {
      rectEntity = entity;
      break;
    }
  }
  ASSERT_TRUE(rectEntity != entt::null);

  Entity filterEntity = document.registry().create();
  document.registry().emplace<components::IdComponent>(filterEntity, RcString("refFilter"));
  components::ComputedFilterComponent computedFilter;
  computedFilter.filterGraph.colorInterpolationFilters = ColorInterpolationFilters::LinearRGB;
  components::FilterNode referencedNode;
  referencedNode.primitive = components::filter_primitive::GaussianBlur{
      .stdDeviationX = 6.0,
      .stdDeviationY = 7.0,
  };
  referencedNode.inputs.push_back(components::FilterInput{});
  computedFilter.filterGraph.nodes.push_back(std::move(referencedNode));
  document.registry().emplace<components::ComputedFilterComponent>(filterEntity,
                                                                   std::move(computedFilter));

  auto& instance = document.registry().get<components::RenderingInstanceComponent>(rectEntity);
  instance.resolvedFilter = std::vector<FilterEffect>{
      FilterEffect(FilterEffect::ElementReference(Reference("#refFilter"))),
      FilterEffect(FilterEffect::HueRotate{45.0}),
  };

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawPath(_, _)).Times(AtLeast(1));
  EXPECT_CALL(renderer, pushFilterLayer(_, _))
      .WillOnce([](const components::FilterGraph& graph, const std::optional<Box2d>& region) {
        EXPECT_FALSE(region.has_value());
        EXPECT_EQ(graph.colorInterpolationFilters, ColorInterpolationFilters::SRGB);
        ASSERT_EQ(graph.nodes.size(), 1u);
        const auto* hue =
            std::get_if<components::filter_primitive::ColorMatrix>(&graph.nodes[0].primitive);
        ASSERT_NE(hue, nullptr);
        EXPECT_THAT(hue->values, testing::ElementsAre(45.0));
      })
      .WillOnce([](const components::FilterGraph& graph, const std::optional<Box2d>& region) {
        ASSERT_TRUE(region.has_value());
        EXPECT_NEAR(region->topLeft.x, 6.0, 1e-6);
        EXPECT_NEAR(region->topLeft.y, 19.0, 1e-6);
        EXPECT_NEAR(region->width(), 48.0, 1e-6);
        EXPECT_NEAR(region->height(), 12.0, 1e-6);
        EXPECT_EQ(graph.colorInterpolationFilters, ColorInterpolationFilters::LinearRGB);
        ASSERT_EQ(graph.nodes.size(), 1u);
        const auto* blur =
            std::get_if<components::filter_primitive::GaussianBlur>(&graph.nodes[0].primitive);
        ASSERT_NE(blur, nullptr);
        EXPECT_DOUBLE_EQ(blur->stdDeviationX, 6.0);
        EXPECT_DOUBLE_EQ(blur->stdDeviationY, 7.0);
      });
  EXPECT_CALL(renderer, popFilterLayer()).Times(2);

  RenderViewport viewport;
  viewport.size = Vector2d(200, 100);
  viewport.devicePixelRatio = 1.0;

  driver.drawEntityRange(document.registry(), rectEntity, rectEntity, viewport, Transform2d());
}

TEST_F(RendererDriverTest, ResolvesSpanFallbackPaintFromAncestorStyle) {
  SVGDocument document = makeDocument(R"svg(
    <text x="10" y="20"
          fill="url(#missing-fill) rgb(200,10,20)"
          stroke="url(#missing-stroke) rgb(10,120,30)">
      <tspan>Text</tspan>
    </text>
  )svg",
                                      Vector2i(120, 40));

  const css::RGBA fallbackFill(200, 10, 20, 255);
  const css::RGBA fallbackStroke(10, 120, 30, 255);

  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillOnce([&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
        const auto spanIt =
            std::find_if(text.spans.begin(), text.spans.end(), [](const auto& span) {
              return std::string_view(span.text).substr(span.start, span.end - span.start) ==
                     "Text";
            });
        ASSERT_NE(spanIt, text.spans.end());
        const auto* fill = std::get_if<PaintServer::Solid>(&spanIt->resolvedFill);
        const auto* stroke = std::get_if<PaintServer::Solid>(&spanIt->resolvedStroke);
        ASSERT_NE(fill, nullptr);
        ASSERT_NE(stroke, nullptr);
        EXPECT_EQ(fill->color.resolve(css::RGBA(0, 0, 0, 255), 1.0f), fallbackFill);
        EXPECT_EQ(stroke->color.resolve(css::RGBA(0, 0, 0, 255), 1.0f), fallbackStroke);
      });

  driver.draw(document);
}

/// A sink holding one warning at a location with @p line.
ParseWarningSink WarningOnLine(std::size_t line) {
  ParseWarningSink sink;
  sink.add(ParseDiagnostic::Warning(
      "Repeated warning",
      FileOffset::OffsetWithLineInfo(4, FileOffset::LineInfo{.line = line, .offsetOnLine = 4})));
  return sink;
}

// Two preparations whose warnings differ only in line information found different warnings, so a
// later collecting sink receives both.
TEST(SubDocumentWarningsTest, BatchesDifferingOnlyInLineInfoAreBothHeld) {
  SVGDocument subDocument;
  const ParseWarningSink first = WarningOnLine(1);
  const ParseWarningSink second = WarningOnLine(2);
  details::HoldSubDocumentWarnings(subDocument.registry(), first);
  details::HoldSubDocumentWarnings(subDocument.registry(), second);
  ParseWarningSink host;
  details::DeliverHeldSubDocumentWarnings(subDocument.registry(), host);
  EXPECT_THAT(host.warnings(),
              testing::ElementsAre(first.warnings().front(), second.warnings().front()));
}

TEST_F(RendererDriverTest, ComputeEntityRangeBoundsDistinguishesEmptyFromUnmodeledContent) {
  auto document = makeDocument(R"svg(
    <defs>
      <marker id="m" markerWidth="4" markerHeight="4"><rect width="4" height="4" fill="red"/></marker>
      <filter id="droppedFilter"><feOffset/></filter>
    </defs>
    <rect id="hidden" x="2" y="2" width="10" height="10" fill="red" display="none"/>
    <use id="missingUse" href="#doesNotExist"/>
    <rect id="zeroWidth" x="2" y="2" width="0" height="20" fill="blue"/>
    <g id="failedFilter" filter="url(#droppedFilter)">
      <rect x="2" y="2" width="10" height="10" fill="purple"/>
    </g>
    <rect id="missingFilter" x="2" y="2" width="10" height="10" fill="green"
          filter="url(#doesNotExist)"/>
    <path id="marked" d="M4 4 L20 20" stroke="black" marker-end="url(#m)"/>
    <text id="label" x="4" y="20">hi</text>
  )svg",
                               Vector2i(64, 64));
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, false, warnings);
  const auto droppedFilter = document.querySelector("#droppedFilter");
  ASSERT_THAT(droppedFilter, testing::Ne(std::nullopt));
  droppedFilter->entityHandle().remove<components::ComputedFilterComponent>();
  const RenderViewport viewport{.size = Vector2d(64, 64)};

  const auto checkBounds = [&](std::string_view selector, bool expectedUnknown) {
    SCOPED_TRACE(selector);
    const auto element = document.querySelector(selector);
    ASSERT_THAT(element, testing::Ne(std::nullopt));
    const Entity entity = element->entityHandle().entity();
    bool unknown = !expectedUnknown;
    const auto bounds = driver.computeEntityRangeBounds(
        document.registry(), entity, entity, viewport, Transform2d(),
        RendererDriver::EntityRangeBoundsOptions{.clipToCanvas = false, .outUnknown = &unknown});
    EXPECT_THAT(bounds, testing::Eq(std::nullopt));
    EXPECT_THAT(unknown, testing::Eq(expectedUnknown));
  };

  checkBounds("#hidden", /*expectedUnknown=*/false);
  checkBounds("#missingUse", /*expectedUnknown=*/false);
  checkBounds("#zeroWidth", /*expectedUnknown=*/false);
  checkBounds("#failedFilter", /*expectedUnknown=*/false);
  checkBounds("#missingFilter", /*expectedUnknown=*/true);
  checkBounds("#marked", /*expectedUnknown=*/true);
  checkBounds("#label", /*expectedUnknown=*/true);
}

TEST_F(RendererDriverTest, DrawInterruptiblyAbortsMidPrepareBeforeDrawing) {
  std::string body = "<style>.active + rect { fill: green; }</style>";
  for (int i = 0; i < 16; ++i) {
    body += "<rect id=\"r" + std::to_string(i) + "\" x=\"" + std::to_string(i * 4) +
            "\" y=\"0\" width=\"3\" height=\"10\" fill=\"red\"/>";
  }
  const RenderViewport viewport{.size = Vector2d(64, 16)};
  const auto collectEntityIds = [](auto view) {
    std::vector<std::uint32_t> ids;
    for (const Entity entity : view) {
      ids.push_back(static_cast<std::uint32_t>(entt::to_integral(entity)));
    }
    return ids;
  };

  // Case 1: Cancel inside createComputedComponents right after ComputeFrameStyles has populated
  // ComputedStyleComponent, before subsystem instantiation or tree traversal finishes.
  {
    SVGDocument document = makeDocument(body, Vector2i(64, 16));
    const std::size_t initialStyleCount =
        document.registry().view<components::ComputedStyleComponent>().size();
    bool sawComputedStyles = false;
    auto cancelAfterStylePass = [&]() {
      if (document.registry().view<components::ComputedStyleComponent>().size() >
          initialStyleCount) {
        sawComputedStyles = true;
        return true;
      }
      return false;
    };

    EXPECT_CALL(renderer, beginFrame(_)).Times(0);
    EXPECT_CALL(renderer, drawPath(_, _)).Times(0);

    RendererDriver::InterruptibleDrawTimings cancelledTimings;
    EXPECT_FALSE(driver.drawInterruptibly(document, viewport, Transform2d(), cancelAfterStylePass,
                                          &cancelledTimings));
    EXPECT_TRUE(sawComputedStyles);
    EXPECT_THAT(collectEntityIds(document.registry().view<components::ComputedStyleComponent>()),
                testing::IsEmpty())
        << "Mid-prepare cancellation must discard partially computed styles";
    EXPECT_GE(cancelledTimings.prepareMs, 0.0);
    EXPECT_DOUBLE_EQ(cancelledTimings.drawMs, 0.0);

    // Mutate an attribute on the never-built document and verify the follow-up uncancelled render
    // recomputes styles and draws the updated color rather than reusing stale pre-cancel styles.
    auto rect0 = document.querySelector("#r0");
    ASSERT_THAT(rect0, testing::Ne(std::nullopt));
    rect0->setAttribute("fill", "blue");

    ::testing::Mock::VerifyAndClearExpectations(&renderer);
    EXPECT_CALL(renderer, beginFrame(_)).Times(1);
    EXPECT_CALL(renderer, drawPath(_, _)).Times(16);

    RendererDriver::InterruptibleDrawTimings completedTimings;
    EXPECT_TRUE(driver.drawInterruptibly(
        document, viewport, Transform2d(), []() { return false; }, &completedTimings));
    EXPECT_GE(completedTimings.prepareMs, 0.0);
    EXPECT_GE(completedTimings.drawMs, 0.0);

    const auto* computedStyle = document.registry().try_get<components::ComputedStyleComponent>(
        rect0->entityHandle().entity());
    ASSERT_NE(computedStyle, nullptr);
    EXPECT_EQ(computedStyle->properties()->fill.get().value(),
              PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))));
  }

  // Case 2: Cancel inside RenderingContextImpl::traverseTree after some RenderingInstanceComponents
  // have already been emplaced, before traversal completes or drawing begins.
  {
    SVGDocument document = makeDocument(body, Vector2i(64, 16));
    bool sawPartialInstances = false;
    auto cancelMidTraversal = [&]() {
      if (document.registry().view<components::RenderingInstanceComponent>().size() >= 4u) {
        sawPartialInstances = true;
        return true;
      }
      return false;
    };

    ::testing::Mock::VerifyAndClearExpectations(&renderer);
    EXPECT_CALL(renderer, beginFrame(_)).Times(0);
    EXPECT_CALL(renderer, drawPath(_, _)).Times(0);

    RendererDriver::InterruptibleDrawTimings cancelledTimings;
    EXPECT_FALSE(driver.drawInterruptibly(document, viewport, Transform2d(), cancelMidTraversal,
                                          &cancelledTimings));
    EXPECT_TRUE(sawPartialInstances);
    EXPECT_THAT(
        collectEntityIds(document.registry().view<components::RenderingInstanceComponent>()),
        testing::IsEmpty())
        << "Mid-traversal cancellation must invalidate partial render instances";
    EXPECT_THAT(collectEntityIds(document.registry().view<components::ComputedStyleComponent>()),
                testing::IsEmpty())
        << "Mid-traversal cancellation must discard computed styles on a never-built document";
    EXPECT_GE(cancelledTimings.prepareMs, 0.0);
    EXPECT_DOUBLE_EQ(cancelledTimings.drawMs, 0.0);

    // Trigger a sibling-selector match (.active + rect) between traversal cancellation and retry
    // so stale ComputedStyleComponent on #r1 would be exposed.
    auto rect0 = document.querySelector("#r0");
    auto rect1 = document.querySelector("#r1");
    ASSERT_THAT(rect0, testing::Ne(std::nullopt));
    ASSERT_THAT(rect1, testing::Ne(std::nullopt));
    rect0->setAttribute("class", "active");

    ::testing::Mock::VerifyAndClearExpectations(&renderer);
    EXPECT_CALL(renderer, beginFrame(_)).Times(1);
    EXPECT_CALL(renderer, drawPath(_, _)).Times(16);

    RendererDriver::InterruptibleDrawTimings completedTimings;
    EXPECT_TRUE(driver.drawInterruptibly(
        document, viewport, Transform2d(), []() { return false; }, &completedTimings));
    EXPECT_GE(completedTimings.prepareMs, 0.0);
    EXPECT_GE(completedTimings.drawMs, 0.0);

    const auto* siblingStyle = document.registry().try_get<components::ComputedStyleComponent>(
        rect1->entityHandle().entity());
    ASSERT_NE(siblingStyle, nullptr);
    EXPECT_EQ(siblingStyle->properties()->fill.get().value(),
              PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255))));
  }
}

TEST_F(RendererDriverTest, FirstLineOpacityAppliesToDescendantTspanDuringDraw) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <style>
      #zero::first-line { opacity: 0; }
      #composed::first-line { opacity: 0.5; }
    </style>
    <text id="zero" x="10" y="40" font-family="sans-serif" font-size="24"><tspan>Zero</tspan></text>
    <text id="composed" x="10" y="80" font-family="sans-serif" font-size="24"><tspan opacity="0.4">Half</tspan></text>
  )svg",
                                      Vector2i(200, 100));

  std::optional<double> zeroOpacity;
  std::optional<double> halfOpacity;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly(
          [&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
            if (const auto* zeroSpan = FindSpanWithText(text, "Zero")) {
              zeroOpacity = zeroSpan->opacity;
            }
            if (const auto* halfSpan = FindSpanWithText(text, "Half")) {
              halfOpacity = halfSpan->opacity;
            }
          });

  driver.draw(document);

  EXPECT_THAT(zeroOpacity, testing::Optional(testing::DoubleNear(0.0, 1e-6)));
  EXPECT_THAT(halfOpacity, testing::Optional(testing::DoubleNear(0.2, 1e-6)));
}

TEST_F(RendererDriverTest, FirstLetterPseudoStylePreservesUseOccurrencePaintAndFont) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <style>
      text::first-letter { font-weight: bold; }
    </style>
    <defs>
      <text id="t" x="10" y="60" font-family="sans-serif">Hello</text>
    </defs>
    <use href="#t" fill="red" font-size="30"/>
  )svg",
                                      Vector2i(200, 100));

  std::optional<components::ResolvedPaintServer> firstFill;
  std::optional<components::ResolvedPaintServer> restFill;
  std::optional<int> firstWeight;
  std::optional<int> restWeight;
  std::optional<double> firstFontSize;
  std::optional<double> restFontSize;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly(
          [&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
            if (const auto* h = FindSpanWithText(text, "H")) {
              firstFill = h->resolvedFill;
              firstWeight = h->fontWeight;
              firstFontSize = h->fontSize.value;
            }
            if (const auto* ello = FindSpanWithText(text, "ello")) {
              restFill = ello->resolvedFill;
              restWeight = ello->fontWeight;
              restFontSize = ello->fontSize.value;
            }
          });

  driver.draw(document);

  const PaintServer::Solid kRed(css::Color(css::RGBA(255, 0, 0, 255)));
  EXPECT_THAT(firstFill, testing::Optional(testing::VariantWith<PaintServer::Solid>(kRed)));
  EXPECT_THAT(restFill, testing::Optional(testing::VariantWith<PaintServer::Solid>(kRed)));
  EXPECT_THAT(firstWeight, testing::Optional(700));
  EXPECT_THAT(restWeight, testing::Optional(400));
  EXPECT_THAT(firstFontSize, testing::Optional(testing::DoubleNear(30.0, 1e-6)));
  EXPECT_THAT(restFontSize, testing::Optional(testing::DoubleNear(30.0, 1e-6)));
}

TEST_F(RendererDriverTest, FirstLetterRelativeFontSizeResolvesAgainstUseOccurrenceFont) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <style>
      text::first-letter { font-size: 200%; }
    </style>
    <defs>
      <text id="t" x="10" y="60" font-family="sans-serif">Hello</text>
    </defs>
    <use href="#t" font-size="30"/>
  )svg",
                                      Vector2i(200, 100));

  std::optional<double> firstFontSize;
  std::optional<double> restFontSize;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly(
          [&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
            if (const auto* h = FindSpanWithText(text, "H")) {
              firstFontSize = h->fontSize.value;
            }
            if (const auto* ello = FindSpanWithText(text, "ello")) {
              restFontSize = ello->fontSize.value;
            }
          });

  driver.draw(document);

  EXPECT_THAT(firstFontSize, testing::Optional(testing::DoubleNear(60.0, 1e-6)));
  EXPECT_THAT(restFontSize, testing::Optional(testing::DoubleNear(30.0, 1e-6)));
}

TEST_F(RendererDriverTest, FirstLineWrapTrimmingIsIndependentPerUseOccurrence) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <style>
      text { inline-size: 80px; }
      text::first-line { fill: red; }
    </style>
    <defs>
      <text id="t" x="10" y="40" font-family="sans-serif">aaa bbb ccc</text>
    </defs>
    <use href="#t" font-size="24"/>
    <use href="#t" y="60" font-size="6"/>
  )svg",
                                      Vector2i(200, 140));

  struct DrawRecord {
    std::size_t styledSpanCount = 0;
    std::size_t unstyledSpanCount = 0;
  };
  std::vector<DrawRecord> draws;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly(
          [&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
            DrawRecord record;
            for (const auto& span : text.spans) {
              if (span.pseudoStyle) {
                ++record.styledSpanCount;
              } else {
                ++record.unstyledSpanCount;
              }
            }
            draws.push_back(record);
          });

  driver.draw(document);

  ASSERT_THAT(draws, SizeIs(2));
  EXPECT_GE(draws[0].styledSpanCount, 1u);
  EXPECT_GE(draws[0].unstyledSpanCount, 1u);
  EXPECT_GE(draws[1].styledSpanCount, 1u);
  EXPECT_EQ(draws[1].unstyledSpanCount, 0u);

  const auto textElement = document.querySelector("#t");
  ASSERT_THAT(textElement, testing::Optional(testing::_));
  const auto* sharedText = textElement->entityHandle().try_get<components::ComputedTextComponent>();
  ASSERT_NE(sharedText, nullptr);
  EXPECT_TRUE(sharedText->needsWrappedFirstLineTrim);
}

TEST_F(RendererDriverTest, FirstLetterVarResolvesAgainstUseOccurrenceCustomProperties) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <style>
      text::first-line { fill: var(--line-accent); }
      text::first-letter { fill: var(--accent, blue); }
    </style>
    <defs>
      <text id="t" x="10" y="50" font-family="sans-serif" font-size="24">Hello</text>
    </defs>
    <use href="#t" style="--accent: red; --line-accent: green"/>
    <use href="#t" y="40"/>
  )svg",
                                      Vector2i(200, 120));

  std::vector<components::ResolvedPaintServer> firstLetterFills;
  std::vector<components::ResolvedPaintServer> restFills;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly(
          [&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
            if (const auto* h = FindSpanWithText(text, "H")) {
              firstLetterFills.push_back(h->resolvedFill);
            }
            if (const auto* ello = FindSpanWithText(text, "ello")) {
              restFills.push_back(ello->resolvedFill);
            }
          });

  driver.draw(document);

  const PaintServer::Solid kRed(css::Color(css::RGBA(255, 0, 0, 255)));
  const PaintServer::Solid kGreen(css::Color(css::RGBA(0, 128, 0, 255)));
  const PaintServer::Solid kBlue(css::Color(css::RGBA(0, 0, 255, 255)));
  const PaintServer::Solid kBlack(css::Color(css::RGBA(0, 0, 0, 255)));
  ASSERT_THAT(firstLetterFills, SizeIs(2));
  ASSERT_THAT(restFills, SizeIs(2));
  EXPECT_THAT(firstLetterFills[0], testing::VariantWith<PaintServer::Solid>(kRed));
  EXPECT_THAT(firstLetterFills[1], testing::VariantWith<PaintServer::Solid>(kBlue));
  EXPECT_THAT(restFills[0], testing::VariantWith<PaintServer::Solid>(kGreen));
  EXPECT_THAT(restFills[1], testing::VariantWith<PaintServer::Solid>(kBlack));
}

TEST_F(RendererDriverTest, FirstLetterDecorationInheritsFirstLineStyleOnUseOccurrence) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <style>
      text::first-line { fill: blue; font-size: 40px; }
      text::first-letter { text-decoration: underline; }
    </style>
    <defs>
      <text id="t" x="10" y="60" font-family="sans-serif">Hello</text>
    </defs>
    <use href="#t" fill="red" font-size="30"/>
  )svg",
                                      Vector2i(200, 100));

  std::optional<components::ResolvedPaintServer> underlineFill;
  std::optional<double> underlineFontSize;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly(
          [&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
            if (const auto* h = FindSpanWithText(text, "H"); h && h->decorations) {
              for (const auto& origin : h->decorations->origins()) {
                if (origin.lines == TextDecoration::Underline) {
                  underlineFill = origin.fill;
                  if (origin.font) {
                    underlineFontSize = origin.font->usedSizePx;
                  }
                }
              }
            }
          });

  driver.draw(document);

  const PaintServer::Solid kBlue(css::Color(css::RGBA(0, 0, 255, 255)));
  EXPECT_THAT(underlineFill, testing::Optional(testing::VariantWith<PaintServer::Solid>(kBlue)));
  EXPECT_THAT(underlineFontSize, testing::Optional(testing::DoubleNear(40.0, 1e-6)));
}

TEST_F(RendererDriverTest, FirstLineVarPreservesDescendantTspanFillOnUseOccurrence) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <style>
      text::first-line { fill: var(--accent, red); }
    </style>
    <defs>
      <text id="t" x="10" y="50" font-family="sans-serif" font-size="24">
        <tspan fill="blue">Hello</tspan><tspan>World</tspan>
      </text>
    </defs>
    <use href="#t" style="--accent: green"/>
  )svg",
                                      Vector2i(220, 100));

  std::optional<components::ResolvedPaintServer> helloFill;
  std::optional<components::ResolvedPaintServer> worldFill;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly(
          [&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
            if (const auto* hello = FindSpanWithText(text, "Hello")) {
              helloFill = hello->resolvedFill;
            }
            if (const auto* world = FindSpanWithText(text, "World")) {
              worldFill = world->resolvedFill;
            }
          });

  driver.draw(document);

  const PaintServer::Solid kBlue(css::Color(css::RGBA(0, 0, 255, 255)));
  const PaintServer::Solid kGreen(css::Color(css::RGBA(0, 128, 0, 255)));
  EXPECT_THAT(helloFill, testing::Optional(testing::VariantWith<PaintServer::Solid>(kBlue)));
  EXPECT_THAT(worldFill, testing::Optional(testing::VariantWith<PaintServer::Solid>(kGreen)));
}

TEST_F(RendererDriverTest, PseudoOpacityVarsRefreshPerUseOccurrence) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = makeDocument(R"svg(
    <style>
      text::first-line { opacity: var(--line-alpha, 1); }
      text::first-letter { opacity: var(--alpha, 1); }
    </style>
    <defs>
      <text id="t" x="10" y="50" font-family="sans-serif" font-size="24">Hello</text>
    </defs>
    <use href="#t" style="--alpha: 0"/>
    <use href="#t" y="30" style="--line-alpha: 0.5; --alpha: 0.4"/>
    <use href="#t" y="60"/>
  )svg",
                                      Vector2i(200, 150));

  std::vector<double> firstLetterOpacities;
  std::vector<double> restOpacities;
  EXPECT_CALL(renderer, beginFrame(_)).Times(1);
  EXPECT_CALL(renderer, endFrame()).Times(1);
  EXPECT_CALL(renderer, setTransform(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, setPaint(_)).Times(AtLeast(1));
  EXPECT_CALL(renderer, drawText(_, _, _))
      .WillRepeatedly(
          [&](Registry&, const components::ComputedTextComponent& text, const TextParams&) {
            if (const auto* h = FindSpanWithText(text, "H")) {
              firstLetterOpacities.push_back(h->opacity);
            }
            if (const auto* ello = FindSpanWithText(text, "ello")) {
              restOpacities.push_back(ello->opacity);
            }
          });

  driver.draw(document);

  ASSERT_THAT(firstLetterOpacities, SizeIs(3));
  ASSERT_THAT(restOpacities, SizeIs(3));
  EXPECT_NEAR(firstLetterOpacities[0], 0.0, 1e-6);
  EXPECT_NEAR(restOpacities[0], 1.0, 1e-6);
  EXPECT_NEAR(firstLetterOpacities[1], 0.2, 1e-6);
  EXPECT_NEAR(restOpacities[1], 0.5, 1e-6);
  EXPECT_NEAR(firstLetterOpacities[2], 1.0, 1e-6);
  EXPECT_NEAR(restOpacities[2], 1.0, 1e-6);
}

}  // namespace
}  // namespace donner::svg
