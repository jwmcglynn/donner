#include "donner/svg/SVGDocument.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Transform.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/components/XMLDocumentContext.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/AllSVGElements.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGAnimationQuery.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/NodeLifetimeCollector.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/animation/AnimationReference.h"
#include "donner/svg/components/animation/AnimationStateComponent.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/paint/ClipPathComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextRootComponent.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/internal/RenderingDiagnostics.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PaintServer.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/GifEncoder.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RenderingContext.h"

using testing::Eq;
using testing::Optional;

namespace donner::svg {

namespace {

/// Helper to parse an SVG string and return the resulting document.
SVGDocument ParseSVG(std::string_view input, parser::SVGParser::Options options = {}) {
  options.disableUserAttributes = false;

  ParseWarningSink disabled = ParseWarningSink::Disabled();
  auto maybeResult = parser::SVGParser::ParseSVG(input, disabled, options);
  EXPECT_THAT(maybeResult, NoParseError());
  return std::move(maybeResult).result();
}

/// The id of a query result, so a presence assertion prints which element matched.
std::optional<RcString> QueriedId(const std::optional<SVGElement>& element) {
  return element ? std::optional<RcString>(element->id()) : std::nullopt;
}

/// Tag, id and entity of \p element, for test failure messages.
std::string DescribeElement(const SVGElement& element) {
  return "<" + element.tagName().toString() + "> id=\"" + element.id().str() + "\" (entity " +
         std::to_string(entt::to_integral(element.entityHandle().entity())) + ")";
}

/// Matches the same element as \p expected, not one that only looks like it.
MATCHER_P(IsElement, expected,
          std::string(negation ? "is not" : "is") + " the element " + DescribeElement(expected)) {
  *result_listener << "which is " << DescribeElement(arg);
  return arg == expected;
}

/// Matcher to check for an element with the given id.
MATCHER_P(ElementIdEq, id, "") {
  return arg.id() == id;
}

auto TimingReferenceIs(std::string_view id, std::size_t start, std::size_t end) {
  return testing::AllOf(
      testing::Field("sourceId", &SVGAnimationTimingReference::sourceId, std::string(id)),
      testing::Field(
          "sourceIdRange", &SVGAnimationTimingReference::sourceIdRange,
          testing::AllOf(testing::Field("start", &SourceRange::start, FileOffset::Offset(start)),
                         testing::Field("end", &SourceRange::end, FileOffset::Offset(end)))));
}

components::RenderTreeState& EnsureRenderTreeState(Registry& registry) {
  if (!registry.ctx().contains<components::RenderTreeState>()) {
    registry.ctx().emplace<components::RenderTreeState>();
  }
  return registry.ctx().get<components::RenderTreeState>();
}

constexpr std::string_view kSvgNamespaceUri = "http://www.w3.org/2000/svg";
constexpr std::string_view kForeignNamespaceUri = "http://example.test/foreign";

/// Apply a source edit that replaces the first \p needle in \p document's source.
xml::ApplySourceEditResult ReplaceInSource(SVGDocument& document, std::string_view needle,
                                           std::string_view replacement) {
  const std::size_t start = document.source().find(needle);
  if (start == std::string_view::npos) {
    ADD_FAILURE() << "missing source text: " << needle;
    return {};
  }
  return document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + needle.size())},
      .replacement = replacement,
      .sourceVersion = document.sourceVersion(),
  });
}

/// A descriptive element type and its tag.
struct DescriptiveCase {
  std::string_view tag;
  ElementType type;
};

constexpr std::array<DescriptiveCase, 3> kDescriptiveCases = {{
    {"title", ElementType::Title},
    {"desc", ElementType::Desc},
    {"metadata", ElementType::Metadata},
}};

/// The text of a `<title>`, `<desc>` or `<metadata>` element.
RcString DescriptiveText(SVGElement element) {
  switch (element.type()) {
    case ElementType::Title: return element.cast<SVGTitleElement>().textContent();
    case ElementType::Desc: return element.cast<SVGDescElement>().textContent();
    case ElementType::Metadata: return element.cast<SVGMetadataElement>().textContent();
    default: ADD_FAILURE() << "not a descriptive element: " << element.type(); return RcString();
  }
}

}  // namespace

TEST(SVGDocument, Create) {
  SVGDocument document;
  EXPECT_TRUE(document.rootEntityHandle());
  EXPECT_EQ(document.svgElement().ownerDocument(), document);
}

TEST(SVGDocument, UnsafeRegistryNamesRawEscapeHatch) {
  SVGDocument document;

  EXPECT_EQ(&document.unsafeRegistry(), &document.registry());
}

TEST(SVGDocument, RenderingDiagnosticsDoesNotBuildOrConsumeRenderingState) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="shape" width="10" height="10"/></svg>)");
  auto element = document.querySelector("#shape");
  ASSERT_TRUE(element.has_value());
  const auto revision = document.handle()->revision();
  const auto before = internal::CaptureRenderingDiagnostics(document, 0);
  EXPECT_TRUE(before.instances.empty());
  EXPECT_EQ(element->computedStyleIfPresent(), nullptr);
  EXPECT_EQ(document.handle()->revision(), revision);

  Renderer renderer;
  renderer.draw(document);
  const auto captured = internal::CaptureRenderingDiagnostics(document, 1);
  ASSERT_TRUE(captured.state.has_value());
  EXPECT_TRUE(captured.state->hasBeenBuilt);
  EXPECT_GT(captured.instanceCount, 0u);
  EXPECT_EQ(captured.instances.size(), 1u);

  element->setId("changed");
  const auto changedRevision = document.handle()->revision();
  const bool pending = document.hasPendingRenderInvalidation();
  const auto pendingState = internal::CaptureRenderingDiagnostics(document, 0);
  EXPECT_TRUE(pendingState.instances.empty());
  EXPECT_TRUE(pendingState.dirtyEntities.empty());
  EXPECT_EQ(document.hasPendingRenderInvalidation(), pending);
  EXPECT_EQ(document.handle()->revision(), changedRevision);
  EXPECT_TRUE(captured.state->hasBeenBuilt);
}

/// Matches an \ref internal::VisibleFillCount.
static auto FillCountIs(std::size_t instances, std::size_t matching) {
  return testing::AllOf(
      testing::Field("instances", &internal::VisibleFillCount::instances, instances),
      testing::Field("matching", &internal::VisibleFillCount::matching, matching));
}

TEST(SVGDocument, CountVisibleFillsResolvesCurrentColorOfEachInstance) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg">
    <defs><rect id="shape" width="10" height="10" fill="currentColor"/></defs>
    <g id="group" color="#0000ff"><use href="#shape"/></g>
    <use href="#shape" color="#ff0000"/>
  </svg>)");
  const auto shape = document.querySelector("#shape");
  auto group = document.querySelector("#group");
  ASSERT_THAT(shape, testing::Ne(std::nullopt));
  ASSERT_THAT(group, testing::Ne(std::nullopt));

  Renderer renderer;
  renderer.draw(document);
  EXPECT_THAT(internal::CountVisibleFills(document, *shape, css::RGBA::RGB(0, 0, 0xFF)),
              FillCountIs(2, 1));
  EXPECT_THAT(internal::CountVisibleFills(document, *shape, css::RGBA::RGB(0xFF, 0, 0)),
              FillCountIs(2, 1));

  group->setAttribute("color", "#ff0000");
  renderer.draw(document);
  EXPECT_THAT(internal::CountVisibleFills(document, *shape, css::RGBA::RGB(0xFF, 0, 0)),
              FillCountIs(2, 2));
}

// An edit drops the computed style at once, while the instance stays until the next draw.
TEST(SVGDocument, CountVisibleFillsWithoutComputedStyleIsNoMatch) {
  auto document = ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <linearGradient id="gradient"><stop stop-color="blue"/></linearGradient>
    <rect id="shape" width="10" height="10" fill="#0000ff"/>
    <rect id="painted" width="10" height="10" fill="url(#gradient)"/>
  </svg>)svg");
  auto shape = document.querySelector("#shape");
  auto painted = document.querySelector("#painted");
  const auto gradient = document.querySelector("#gradient");
  ASSERT_THAT(shape, testing::Ne(std::nullopt));
  ASSERT_THAT(painted, testing::Ne(std::nullopt));
  ASSERT_THAT(gradient, testing::Ne(std::nullopt));
  Renderer renderer;
  renderer.draw(document);
  EXPECT_THAT(internal::CountVisibleFills(document, *shape, css::RGBA::RGB(0, 0, 0xFF)),
              FillCountIs(1, 1));
  EXPECT_THAT(internal::CountVisibleFills(document, *painted, std::cref(*gradient)),
              FillCountIs(1, 1));

  shape->setAttribute("fill", "#ff0000");
  EXPECT_THAT(internal::CountVisibleFills(document, *shape, css::RGBA::RGB(0, 0, 0xFF)),
              FillCountIs(1, 0));
  painted->setAttribute("fill", "#ff0000");
  EXPECT_THAT(internal::CountVisibleFills(document, *painted, std::cref(*gradient)),
              FillCountIs(1, 0));

  renderer.draw(document);
  EXPECT_THAT(internal::CountVisibleFills(document, *shape, css::RGBA::RGB(0xFF, 0, 0)),
              FillCountIs(1, 1));
}

TEST(SVGDocument, CanvasSize) {
  SVGDocument document;
  EXPECT_EQ(document.canvasSize(), Vector2i(512, 512));
  EXPECT_EQ(document.canvasSizeOverride(), std::nullopt);

  document.setCanvasSize(100, 200);
  EXPECT_EQ(document.canvasSize(), Vector2i(100, 200));
  EXPECT_EQ(document.canvasSizeOverride(), std::optional(Vector2i(100, 200)));

  document.useAutomaticCanvasSize();
  EXPECT_EQ(document.canvasSize(), Vector2i(512, 512));
  EXPECT_EQ(document.canvasSizeOverride(), std::nullopt);
}

TEST(SVGDocument, SetCanvasSizeNoOpDoesNotInvalidateBuiltRenderTree) {
  SVGDocument document;
  document.setCanvasSize(100, 200);

  auto& renderState = EnsureRenderTreeState(document.registry());
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
  document.registry().clear<components::DirtyFlagsComponent>();

  document.setCanvasSize(100, 200);

  EXPECT_FALSE(document.hasPendingRenderInvalidation());
  EXPECT_EQ(document.canvasSize(), Vector2i(100, 200));

  document.setCanvasSize(100, 201);

  EXPECT_TRUE(document.hasPendingRenderInvalidation());
  EXPECT_EQ(document.canvasSize(), Vector2i(100, 201));
}

/// Matches \ref css::MediaSettings field by field.
testing::Matcher<const css::MediaSettings&> MediaSettingsAre(css::MediaType mediaType,
                                                             css::ColorScheme colorScheme,
                                                             double resolution) {
  return testing::AllOf(
      testing::Field("mediaType", &css::MediaSettings::mediaType, Eq(mediaType)),
      testing::Field("colorScheme", &css::MediaSettings::colorScheme, Eq(colorScheme)),
      testing::Field("resolution", &css::MediaSettings::resolution, Eq(resolution)));
}

TEST(SVGDocument, MediaSettingsChooseStylesheetRules) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="10" height="10">
      <style>
        @media (prefers-color-scheme: dark) { rect { stroke-width: 2 } }
        @media print { rect { stroke-width: 3 } }
        @media (min-resolution: 2dppx) { rect { stroke-width: 4 } }
      </style>
      <rect id="r" width="10" height="10"/>
    </svg>)svg");
  const auto strokeWidth = [&] {
    return document.querySelector("#r")->getComputedStyle().strokeWidth.get();
  };
  const auto isPx = [](double value) {
    return testing::Optional(Lengthd(value, Lengthd::Unit::None));
  };
  EXPECT_THAT(document.mediaSettings(),
              MediaSettingsAre(css::MediaType::Screen, css::ColorScheme::Light, 1.0));
  EXPECT_THAT(strokeWidth(), isPx(1));

  document.setMediaSettings({.colorScheme = css::ColorScheme::Dark});
  EXPECT_THAT(document.mediaSettings(),
              MediaSettingsAre(css::MediaType::Screen, css::ColorScheme::Dark, 1.0));
  EXPECT_THAT(strokeWidth(), isPx(2));
  document.setMediaSettings({.mediaType = css::MediaType::Print});
  EXPECT_THAT(strokeWidth(), isPx(3));
  document.setMediaSettings({.resolution = 2.0});
  EXPECT_THAT(strokeWidth(), isPx(4));
  document.setMediaSettings({});
  EXPECT_THAT(strokeWidth(), isPx(1));
}

TEST(SVGDocument, MediaSettingsInvalidateOnlyWhenTheyDiffer) {
  // No rule of the document itself depends on the settings, but a document it draws could.
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="10" height="10">
      <image width="10" height="10" href="external.svg"/>
    </svg>)svg");
  auto& renderState = EnsureRenderTreeState(document.registry());
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
  document.registry().clear<components::DirtyFlagsComponent>();
  const std::uint64_t revision = document.handle()->revision();

  document.setMediaSettings({});
  EXPECT_FALSE(document.hasPendingRenderInvalidation());
  EXPECT_EQ(document.handle()->revision(), revision);

  document.setMediaSettings({.colorScheme = css::ColorScheme::Dark});
  EXPECT_TRUE(document.hasPendingRenderInvalidation());
  EXPECT_GT(document.handle()->revision(), revision);
}

TEST(SVGDocument, MediaSettingsReplaceAnInvalidResolution) {
  auto document = ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg"/>)svg");
  for (const double resolution : {0.0, -2.0, std::numeric_limits<double>::quiet_NaN()}) {
    SCOPED_TRACE(resolution);
    document.setMediaSettings({.resolution = 2.0});
    document.setMediaSettings({.resolution = resolution});
    EXPECT_THAT(document.mediaSettings(), testing::Eq(css::MediaSettings()));
  }
}

TEST(SVGDocument, SetTimeNoOpDoesNotInvalidateBuiltRenderTree) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="10" height="10">
      <rect width="10" height="10" fill="red">
        <animate attributeName="opacity" from="1" to="0" dur="10s"/>
      </rect>
    </svg>)svg");
  document.setTime(5.0);
  EXPECT_EQ(document.currentTime(), 5.0);

  auto& renderState = EnsureRenderTreeState(document.registry());
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
  document.registry().clear<components::DirtyFlagsComponent>();

  document.setTime(5.0);

  EXPECT_FALSE(document.hasPendingRenderInvalidation());
  EXPECT_EQ(document.currentTime(), 5.0);

  document.setTime(6.0);

  EXPECT_TRUE(document.hasPendingRenderInvalidation());
  EXPECT_EQ(document.currentTime(), 6.0);
}

TEST(SVGDocument, SetTimeWithoutDeclarativeAnimationsDoesNotInvalidateRenderTree) {
  SVGDocument document;
  document.setTime(5.0);
  EXPECT_EQ(document.currentTime(), 5.0);

  auto& renderState = EnsureRenderTreeState(document.registry());
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
  document.registry().clear<components::DirtyFlagsComponent>();

  document.setTime(6.0);

  EXPECT_FALSE(document.hasPendingRenderInvalidation());
  EXPECT_FALSE(renderState.needsFullRebuild);
  EXPECT_FALSE(renderState.needsFullStyleRecompute);
  EXPECT_EQ(document.currentTime(), 6.0);
}

TEST(SVGDocument, UserLanguagesRoundTripAndNoOpSkipsInvalidation) {
  SVGDocument document;
  EXPECT_THAT(document.userLanguages(), testing::ElementsAre(RcString("en")));

  auto& renderState = EnsureRenderTreeState(document.registry());
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
  document.registry().clear<components::DirtyFlagsComponent>();

  document.setUserLanguages({RcString("en")});

  EXPECT_FALSE(document.hasPendingRenderInvalidation());
  EXPECT_THAT(document.userLanguages(), testing::ElementsAre(RcString("en")));

  document.setUserLanguages({RcString("de"), RcString("en")});

  EXPECT_TRUE(document.hasPendingRenderInvalidation());
  EXPECT_THAT(document.userLanguages(), testing::ElementsAre(RcString("de"), RcString("en")));
}

/// The render invalidation a document has pending, for comparing two setters' effects.
struct PendingInvalidation {
  bool needsFullRebuild = false;
  bool needsFullStyleRecompute = false;
  bool needsInstanceRebuild = false;
  size_t dirtyEntities = 0;

  bool operator==(const PendingInvalidation&) const = default;

  friend std::ostream& operator<<(std::ostream& os, const PendingInvalidation& value) {
    return os << "{fullRebuild=" << value.needsFullRebuild
              << " fullStyle=" << value.needsFullStyleRecompute
              << " instances=" << value.needsInstanceRebuild
              << " dirtyEntities=" << value.dirtyEntities << "}";
  }
};

/// Marks \p document's render tree as built and clean, then runs \p change and reports what it
/// invalidated.
template <typename Change>
PendingInvalidation InvalidationOf(SVGDocument& document, Change change) {
  auto& renderState = EnsureRenderTreeState(document.registry());
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
  renderState.needsInstanceRebuild = false;
  document.registry().clear<components::DirtyFlagsComponent>();
  change(document);
  const auto& after = EnsureRenderTreeState(document.registry());
  return PendingInvalidation{
      .needsFullRebuild = after.needsFullRebuild,
      .needsFullStyleRecompute = after.needsFullStyleRecompute,
      .needsInstanceRebuild = after.needsInstanceRebuild,
      .dirtyEntities = document.registry().view<components::DirtyFlagsComponent>().size(),
  };
}

TEST(SVGDocument, SupportedExtensionsRoundTripAndNoOpSkipsInvalidation) {
  SVGDocument document;
  EXPECT_THAT(document.supportedExtensions(), testing::IsEmpty());

  EXPECT_THAT(InvalidationOf(document, [](SVGDocument& d) { d.setSupportedExtensions({}); }),
              testing::Eq(PendingInvalidation{}));
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());

  document.setSupportedExtensions({RcString("https://example.test/b"),
                                   RcString("https://example.test/a"),
                                   RcString("https://example.test/b"), RcString("")});
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());
  EXPECT_THAT(
      document.supportedExtensions(),
      testing::ElementsAre(RcString("https://example.test/a"), RcString("https://example.test/b")));

  // The same set in another order and with duplicates is no change.
  EXPECT_THAT(InvalidationOf(document,
                             [](SVGDocument& d) {
                               d.setSupportedExtensions({RcString("https://example.test/a"),
                                                         RcString("https://example.test/b"),
                                                         RcString("https://example.test/a")});
                             }),
              testing::Eq(PendingInvalidation{}));
}

TEST(SVGDocument, SupportedExtensionsInvalidateWhatUserLanguagesInvalidate) {
  constexpr std::string_view kSource = R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">
      <switch><g requiredExtensions="https://example.test/a" systemLanguage="de"><rect/></g>
      <rect/></switch>
    </svg>)";
  SVGDocument languages = ParseSVG(kSource);
  SVGDocument extensions = ParseSVG(kSource);

  const PendingInvalidation byLanguages = InvalidationOf(
      languages, [](SVGDocument& d) { d.setUserLanguages({RcString("de"), RcString("en")}); });
  const PendingInvalidation byExtensions = InvalidationOf(extensions, [](SVGDocument& d) {
    d.setSupportedExtensions({RcString("https://example.test/a")});
  });
  EXPECT_THAT(byExtensions, testing::Eq(byLanguages));
  EXPECT_THAT(byExtensions, testing::Ne(PendingInvalidation{}));
}

TEST(SVGDocument, CanvasSizeFromFile) {
  {
    auto document = ParseSVG(R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      </svg>
    )");
    EXPECT_EQ(document.canvasSize(), Vector2i(200, 200));
  }

  {
    auto document = ParseSVG(R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="100" height="200">
      </svg>
    )");
    EXPECT_EQ(document.canvasSize(), Vector2i(100, 200));
  }
}

TEST(SVGDocument, CanvasOverrideContainsFreshCssRootSizeBeforeAndAfterRender) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>svg { width:100px; height:50px }</style>
    </svg>
  )svg");
  document.setCanvasSize(200, 200);

  EXPECT_THAT(document.canvasSize(), Vector2Eq(200, 100));

  Renderer renderer;
  renderer.draw(document);
  EXPECT_THAT(document.canvasSize(), Vector2Eq(200, 100));
}

TEST(SVGDocument, CanvasOverrideReadsFreshGeometryWithoutPreparingStyleOrFonts) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="50"/>
  )svg");
  document.setCanvasSize(200, 200);
  const Entity root = document.svgElement().entityHandle().entity();

  EXPECT_FALSE(document.registry().all_of<components::ComputedStyleComponent>(root));
  EXPECT_FALSE(document.registry().ctx().contains<FontMetricsProvider>());
  EXPECT_THAT(document.canvasSize(), Vector2Eq(200, 100));
  EXPECT_FALSE(document.registry().all_of<components::ComputedStyleComponent>(root));
  EXPECT_FALSE(document.registry().ctx().contains<FontMetricsProvider>());
}

TEST(SVGDocument, CanvasOverridePreparesOnlyRequiredCssRootDependencies) {
  for (const auto& [declarations, expectsFontMetrics] :
       std::array<std::pair<std::string_view, bool>, 3>{
           std::pair{"width:100px;height:50px", false},
           std::pair{"font-size:20px;width:5em;height:2.5em", false},
           std::pair{"font-size:20px;width:100ex;height:50ex", true},
       }) {
    SCOPED_TRACE(declarations);
    auto document = ParseSVG(std::string(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg"><style>svg {)svg") +
                             std::string(declarations) + "}</style></svg>");
    document.setCanvasSize(200, 200);

    EXPECT_EQ(document.registry().ctx().contains<FontMetricsProvider>(), expectsFontMetrics);
    EXPECT_THAT(document.canvasSize(), Vector2Eq(200, 100));
    EXPECT_EQ(document.registry().ctx().contains<FontMetricsProvider>(), expectsFontMetrics);
    EXPECT_THAT(document.canvasSize(), Vector2Eq(200, 100));
  }
}

TEST(SVGDocument, SourceBackedAccessorsReflectParsedXmlSource) {
  SVGDocument emptyDocument;
  EXPECT_FALSE(emptyDocument.hasSourceStore());
  EXPECT_THAT(emptyDocument.source(), Eq(std::string_view()));
  EXPECT_EQ(emptyDocument.sourceVersion(), 0u);

  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r"/></svg>)");

  EXPECT_TRUE(document.hasSourceStore());
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(<rect id="r"/>)"));
  EXPECT_EQ(document.sourceVersion(), 0u);
}

/// Installing new source text through the document's XML facade replaces its source store. The
/// document's own source accessors, which the editor reads without document access, must then
/// report the new store rather than the one the document was parsed with.
TEST(SVGDocument, SourceAccessorsReportSourceInstalledThroughTheXmlDocument) {
  SVGDocument document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r"/></svg>)");
  // One edit first, so the parsed store's version differs from that of a new store.
  std::optional<SVGElement> rect = document.querySelector("#r");
  ASSERT_TRUE(rect.has_value());
  ASSERT_TRUE(document.setElementAttribute(*rect, "width", "4").applied);
  ASSERT_EQ(document.sourceVersion(), 1u);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  constexpr std::string_view kReplacement =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><circle r="2"/></svg>)";
  document.withWriteAccess([&document, kReplacement](DocumentWriteAccess& /*access*/) {
    document.xmlDocument().setSource(std::string(kReplacement));
  });

  EXPECT_TRUE(document.hasSourceStore());
  EXPECT_THAT(document.source(), Eq(kReplacement));
  EXPECT_EQ(document.sourceVersion(), document.xmlDocument().sourceVersion());
  EXPECT_GT(document.sourceVersion(), 1u);
}

/// A document built from an XML tree without source text has no source store until source text is
/// installed through its XML facade, and its source accessors must report the store from then on.
TEST(SVGDocument, SourceAccessorsReportSourceInstalledOnADocumentBuiltWithoutSource) {
  xml::XMLDocument xmlTree;
  xml::XMLNode svg = xml::XMLNode::CreateElementNode(xmlTree, "svg");
  svg.setAttribute("xmlns", "http://www.w3.org/2000/svg");
  xmlTree.root().appendChild(svg);
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseXMLDocument(std::move(xmlTree), disabled);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed).result();
  ASSERT_FALSE(document.hasSourceStore());
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  constexpr std::string_view kSource = R"(<svg xmlns="http://www.w3.org/2000/svg"/>)";
  document.withWriteAccess([&document, kSource](DocumentWriteAccess& /*access*/) {
    document.xmlDocument().setSource(std::string(kSource));
  });

  EXPECT_TRUE(document.hasSourceStore());
  EXPECT_THAT(document.source(), Eq(kSource));
  EXPECT_EQ(document.sourceVersion(), document.xmlDocument().sourceVersion());
}

TEST(SVGDocument, PendingRenderInvalidationRequiresBuiltRenderTree) {
  SVGDocument document;

  EXPECT_FALSE(document.hasPendingRenderInvalidation());

  auto& renderState = document.registry().ctx().emplace<components::RenderTreeState>();
  renderState.hasBeenBuilt = false;
  renderState.needsFullRebuild = true;
  renderState.needsFullStyleRecompute = true;
  document.svgElement().entityHandle().get_or_emplace<components::DirtyFlagsComponent>().mark(
      components::DirtyFlagsComponent::RenderInstance);

  EXPECT_FALSE(document.hasPendingRenderInvalidation());
}

TEST(SVGDocument, PendingRenderInvalidationReflectsDirtyFlagsAndFullInvalidation) {
  SVGDocument document;
  Registry& registry = document.registry();
  auto& renderState = EnsureRenderTreeState(registry);
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
  registry.clear<components::DirtyFlagsComponent>();

  EXPECT_FALSE(document.hasPendingRenderInvalidation());

  document.svgElement().entityHandle().get_or_emplace<components::DirtyFlagsComponent>().mark(
      components::DirtyFlagsComponent::RenderInstance);

  EXPECT_TRUE(document.hasPendingRenderInvalidation());

  registry.clear<components::DirtyFlagsComponent>();
  renderState.needsFullRebuild = true;
  renderState.needsFullStyleRecompute = false;

  EXPECT_TRUE(document.hasPendingRenderInvalidation());

  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = true;

  EXPECT_TRUE(document.hasPendingRenderInvalidation());
}

TEST(SVGDocument, QuerySelector) {
  {
    auto document = ParseSVG(R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <rect id="rect1" x="10" y="10" width="100" height="100" />
        <rect id="rect2" x="10" y="10" width="100" height="100" />
      </svg>
    )");

    EXPECT_THAT(document.querySelector("rect"), Optional(ElementIdEq("rect1")));
    EXPECT_THAT(document.querySelector("#rect2"), Optional(ElementIdEq("rect2")));
    EXPECT_THAT(document.querySelector("svg > :nth-child(2)"), Optional(ElementIdEq("rect2")));
    EXPECT_THAT(document.querySelector("does-not-exist"), Eq(std::nullopt));
    EXPECT_THAT(document.querySelector("["), Eq(std::nullopt));
  }
}

TEST(SVGDocument, UseTraversalFindsAuthoredChildrenBeforeAndAfterRendering) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20">
      <defs><rect id="shape" width="8" height="8"/></defs>
      <use id="host" href="#shape">
        <title id="label">Label</title>
        <desc id="description">Description</desc>
      </use>
      <use id="empty-host" href="#shape" x="10"/>
      <g><title id="group-label">Group label</title></g>
    </svg>
  )");

  auto host = document.querySelector("#host");
  ASSERT_THAT(host, Optional(ElementIdEq("host")));
  const auto emptyHost = document.querySelector("#empty-host");
  ASSERT_THAT(emptyHost, Optional(ElementIdEq("empty-host")));
  const auto expectAuthoredChildren = [&] {
    EXPECT_THAT(host->firstChild(), Optional(ElementIdEq("label")));
    EXPECT_THAT(host->lastChild(), Optional(ElementIdEq("description")));
    EXPECT_THAT(document.querySelector("#label"), Optional(ElementIdEq("label")));
    EXPECT_THAT(document.querySelector("use > title"), Optional(ElementIdEq("label")));
    EXPECT_THAT(host->querySelector(":scope > desc"), Optional(ElementIdEq("description")));
    EXPECT_THAT(document.querySelector("#group-label"), Optional(ElementIdEq("group-label")));
    EXPECT_THAT(QueriedId(document.querySelector("use > rect")), Eq(std::nullopt));
    EXPECT_THAT(QueriedId(emptyHost->firstChild()), Eq(std::nullopt));
    EXPECT_THAT(QueriedId(emptyHost->lastChild()), Eq(std::nullopt));
  };

  {
    SCOPED_TRACE("before rendering");
    expectAuthoredChildren();
  }

  Renderer renderer;
  renderer.draw(document);

  {
    SCOPED_TRACE("after rendering");
    expectAuthoredChildren();
  }
}

TEST(SVGDocument, UseTraversalFollowsAuthoredEditsAfterRendering) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20">
      <defs>
        <rect id="original" width="8" height="8"/>
        <circle id="replacement" cx="4" cy="4" r="4"/>
      </defs>
      <use id="host" href="#original"><title id="label">Label</title></use>
    </svg>
  )");
  auto host = document.querySelector("#host");
  ASSERT_THAT(host, Optional(ElementIdEq("host")));
  auto use = host->cast<SVGUseElement>();
  Renderer renderer;
  renderer.draw(document);

  const auto label = use.firstChild();
  ASSERT_THAT(label, Optional(ElementIdEq("label")));
  EXPECT_THAT(label->parentElement(), Optional(ElementIdEq("host")));

  auto appended = SVGDescElement::Create(document);
  appended.setId("appended");
  use.appendChild(appended);
  EXPECT_THAT(use.lastChild(), Optional(ElementIdEq("appended")));
  EXPECT_THAT(appended.parentElement(), Optional(ElementIdEq("host")));

  auto inserted = SVGTitleElement::Create(document);
  inserted.setId("inserted");
  use.insertBefore(inserted, label);
  EXPECT_THAT(use.firstChild(), Optional(ElementIdEq("inserted")));
  EXPECT_THAT(inserted.nextSibling(), Optional(ElementIdEq("label")));
  EXPECT_THAT(label->previousSibling(), Optional(ElementIdEq("inserted")));

  use.removeChild(appended);
  EXPECT_THAT(QueriedId(appended.parentElement()), Eq(std::nullopt));
  EXPECT_THAT(QueriedId(use.querySelector("#appended")), Eq(std::nullopt));
  EXPECT_THAT(use.lastChild(), Optional(ElementIdEq("label")));

  use.setHref("#replacement");
  renderer.draw(document);
  EXPECT_THAT(use.href(), Eq("#replacement"));
  EXPECT_THAT(use.querySelector(":scope > title"), Optional(ElementIdEq("inserted")));
  EXPECT_THAT(QueriedId(use.querySelector(":scope > circle")), Eq(std::nullopt));

  use.removeAttribute("href");
  renderer.draw(document);
  EXPECT_THAT(use.href(), Eq(""));
  EXPECT_THAT(use.firstChild(), Optional(ElementIdEq("inserted")));
  EXPECT_THAT(use.lastChild(), Optional(ElementIdEq("label")));
  EXPECT_THAT(inserted.parentElement(), Optional(ElementIdEq("host")));
}

TEST(SVGDocument, TitledGradientInheritsStopsAndExposesItsOwnTitle) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20">
      <defs>
        <linearGradient id="swatch">
          <stop offset="0" stop-color="red"/>
          <stop offset="1" stop-color="blue"/>
        </linearGradient>
        <linearGradient id="paint" href="#swatch"><title id="label">Paint</title></linearGradient>
      </defs>
      <rect width="20" height="20" fill="url(#paint)"/>
    </svg>
  )svg");
  auto gradient = document.querySelector("#paint");
  ASSERT_THAT(gradient, Optional(ElementIdEq("paint")));
  Renderer renderer;
  renderer.draw(document);

  EXPECT_THAT(gradient->firstChild(), Optional(ElementIdEq("label")));
  EXPECT_THAT(gradient->lastChild(), Optional(ElementIdEq("label")));
  EXPECT_THAT(gradient->querySelector(":scope > title"), Optional(ElementIdEq("label")));
  EXPECT_THAT(QueriedId(gradient->querySelector(":scope > stop")), Eq(std::nullopt));
  const auto* computed = gradient->entityHandle().try_get<components::ComputedGradientComponent>();
  ASSERT_THAT(computed, testing::NotNull());
  EXPECT_THAT(computed->stops,
              testing::ElementsAre(
                  testing::Field(&GradientStop::color, css::Color(css::RGBA(255, 0, 0, 255))),
                  testing::Field(&GradientStop::color, css::Color(css::RGBA(0, 0, 255, 255)))));
}

TEST(SVGDocument, SourceLessApplySourceEditReportsDiagnostic) {
  SVGDocument document;

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)},
      .replacement = "x",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_FALSE(result.applied);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("without XML source text"));
}

TEST(SVGDocument, ApplySourceEditProjectsAttributeValueMutation) {
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red"/></svg>)");
  SVGElement rect = document.querySelector("#r").value();
  const std::size_t valueOffset = document.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "blue",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, xml::ReparseScope::AttributeValue);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("blue")));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(fill="blue")"));
}

TEST(SVGDocument, EmptySelectorPreservesAndRefreshesProjectedGenericText) {
  auto document = ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="generic">word<!--c--> </g><g id="data"><![CDATA[word]]></g>
  </svg>)svg");
  EXPECT_THAT(QueriedId(document.querySelector("#generic:empty")), Eq(std::nullopt));
  auto attribute = ReplaceInSource(document, "id=\"generic\"", "id=\"generic\" class=\"new\"");
  ASSERT_TRUE(attribute.applied);
  ASSERT_THAT(attribute.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(QueriedId(document.querySelector("#generic:empty")), Eq(std::nullopt));
  auto replacement = ReplaceInSource(document, "<g id=\"generic\" class=\"new\">word<!--c--> </g>",
                                     "<g id=\"generic\"/>");
  ASSERT_TRUE(replacement.applied);
  ASSERT_THAT(replacement.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(QueriedId(document.querySelector("#generic:empty")), Optional(testing::_));
  EXPECT_THAT(QueriedId(document.querySelector("#data:empty")), Eq(std::nullopt));
}

TEST(SVGDocument, EmptySelectorTextAuthoritySurvivesSourceAndTypedEdits) {
  auto document = ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <text id="text">initial</text><title id="title">title</title>
  </svg>)svg");
  auto replacement = ReplaceInSource(document, "<text id=\"text\">initial</text>",
                                     "<text id=\"text\">new<!--c--><![CDATA[word]]></text>");
  ASSERT_TRUE(replacement.applied);
  ASSERT_THAT(replacement.diagnostic, Eq(std::nullopt));
  auto text = document.querySelector("#text")->cast<SVGTextElement>();
  auto node = xml::XMLNode::TryCast(text.unsafeEntityHandle()).value();
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::Data || child->type() == xml::XMLNode::Type::CData) {
      child->setValue(" ");
    }
  }
  EXPECT_TRUE(text.isEmptyForSelector(nullptr));
  text.appendText(" ");
  EXPECT_TRUE(text.isEmptyForSelector(nullptr));
  text.appendText("append");
  EXPECT_FALSE(text.isEmptyForSelector(nullptr));
  text.appendText("");
  EXPECT_FALSE(text.isEmptyForSelector(nullptr));
  text.setTextContent("");
  EXPECT_TRUE(text.isEmptyForSelector(nullptr));
  replacement = ReplaceInSource(document, "title</title>", "new<![CDATA[word]]></title>");
  ASSERT_TRUE(replacement.applied);
  ASSERT_THAT(replacement.diagnostic, Eq(std::nullopt));
  auto title = document.querySelector("#title")->cast<SVGTitleElement>();
  EXPECT_FALSE(title.isEmptyForSelector(nullptr));
  title.setTextContent("");
  EXPECT_TRUE(title.isEmptyForSelector(nullptr));
}

TEST(SVGDocument, EmptySelectorKeepsRetainedAuthorityForRawTextDeltas) {
  auto document = ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>
      text { opacity: .2 } text:empty { opacity: .8 }
      #parent { opacity: .4 } #parent:has(> text:empty) { opacity: .6 }
    </style>
    <g id="parent"><text id="text">word</text></g>
  </svg>)svg");
  auto text = document.querySelector("#text").value();
  auto parent = document.querySelector("#parent").value();
  auto xmlDocument = document.xmlDocument();
  auto delta = xml::XMLNode::CreateDataNode(xmlDocument, " ");
  xml::XMLNode::TryCast(text.unsafeEntityHandle())->appendChild(delta);
  EXPECT_THAT(text.getComputedStyle().opacity.get(), Optional(.2));
  EXPECT_THAT(parent.getComputedStyle().opacity.get(), Optional(.4));
  auto changed = ReplaceInSource(document, "word", "new");
  ASSERT_THAT(changed.diagnostic, Eq(std::nullopt));
  EXPECT_FALSE(text.isEmptyForSelector(nullptr));
  changed = ReplaceInSource(document, "new", " ");
  ASSERT_THAT(changed.diagnostic, Eq(std::nullopt));
  EXPECT_TRUE(text.isEmptyForSelector(nullptr));
  EXPECT_THAT(text.getComputedStyle().opacity.get(), Optional(.8));
  EXPECT_THAT(parent.getComputedStyle().opacity.get(), Optional(.6));
}

TEST(SVGDocument, EmptySelectorIgnoresRejectedRawTextProjection) {
  parser::SVGParser::Options options;
  options.maximumContentProjectionChunks = 1;
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="t"> </text></svg>)", options);
  auto text = document.querySelector("#t").value();
  EXPECT_TRUE(text.isEmptyForSelector(nullptr));
  auto changed = ReplaceInSource(document, "<text id=\"t\"> </text>",
                                 "<text id=\"t\">word<![CDATA[other]]></text>");
  ASSERT_TRUE(changed.applied);
  ASSERT_THAT(changed.diagnostic, Optional(testing::_));
  EXPECT_THAT(changed.diagnostic->reason, testing::HasSubstr("too many chunks"));
  EXPECT_EQ(text.entityHandle().get<components::TextComponent>().text, " ");
  EXPECT_TRUE(text.isEmptyForSelector(nullptr));
}

TEST(SVGDocument, EmptySelectorSourceSetterReplacesMaterializedRawText) {
  for (const std::string_view content :
       {"word<![CDATA[other]]>", "<![CDATA[word]]>", " <![CDATA[ ]]>"}) {
    SCOPED_TRACE(content);
    auto document =
        ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="t">seed</text></svg>)");
    const std::string replacement = "<text id=\"t\">" + std::string(content) + "</text>";
    auto changed = ReplaceInSource(document, "<text id=\"t\">seed</text>", replacement);
    ASSERT_THAT(changed.diagnostic, Eq(std::nullopt));
    auto text = document.querySelector("#t").value();
    for (const std::string_view value : {" ", "new & <text>", ""}) {
      auto replaced = document.setElementTextContent(text, value);
      ASSERT_TRUE(replaced.applied);
      ASSERT_THAT(replaced.diagnostic, Eq(std::nullopt));
      auto fresh = ParseSVG(document.source());
      EXPECT_EQ(text.isEmptyForSelector(nullptr),
                fresh.querySelector("#t")->isEmptyForSelector(nullptr));
      EXPECT_EQ(text.cast<SVGTextElement>().textContent(), value);
      EXPECT_EQ(fresh.querySelector("#t")->cast<SVGTextElement>().textContent(), value);
    }
  }
  for (const bool initiallyEmpty : {false, true}) {
    SCOPED_TRACE(initiallyEmpty);
    auto document =
        ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="t">seed</text></svg>)");
    auto changed =
        ReplaceInSource(document, "<text id=\"t\">seed</text>",
                        initiallyEmpty ? "<text id=\"t\"> </text>" : "<text id=\"t\">word</text>");
    ASSERT_THAT(changed.diagnostic, Eq(std::nullopt));
    auto text = document.querySelector("#t").value();
    EXPECT_EQ(text.isEmptyForSelector(nullptr), initiallyEmpty);
    auto replaced = document.setElementTextContent(text, initiallyEmpty ? "new" : " ");
    ASSERT_TRUE(replaced.applied);
    ASSERT_THAT(replaced.diagnostic, Eq(std::nullopt));
    EXPECT_EQ(text.isEmptyForSelector(nullptr), !initiallyEmpty);
  }
}

TEST(SVGDocument, PathLengthQueryAfterRemovingReferencedPaintContent) {
  for (const std::string_view removed : {"pattern", "mask", "marker", "defs"}) {
    SCOPED_TRACE(removed);
    SVGDocument document = ParseSVG(
        R"x(<svg xmlns="http://www.w3.org/2000/svg" width="20" height="20"><defs>)x"
        R"x(<pattern id="p" width="4" height="4"><rect width="2" height="2"/></pattern>)x"
        R"x(<mask id="m"><rect width="9" height="9"/></mask>)x"
        R"x(<marker id="k"><rect width="2" height="2"/></marker></defs>)x"
        R"x(<path d="M0 0H5V6" fill="url(#p)" mask="url(#m)" marker-start="url(#k)"/></svg>)x");
    Renderer renderer;
    renderer.draw(document);
    const Entity source = document.querySelector(removed)->unsafeEntityHandle().entity();
    document.querySelector(removed)->remove();
    ASSERT_FALSE(document.unsafeRegistry().valid(source));
    EXPECT_EQ(document.querySelector("path")->cast<SVGPathElement>().computedPathLength(), 11);
  }
}

/// Draws a document where an `:empty` rule matches a circle, removes the circle, and returns the
/// document before its next frame. The circle is in a group that \p use has an instance of.
SVGDocument RemoveInstancedCircle(std::string_view use) {
  SVGDocument document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg" width="20" height="20">)"
               "<style>circle:empty { stroke-width: 7 }</style>"
               R"(<g id="group"><circle r="3"/><rect width="5" height="6"/></g>)" +
               std::string(use) + "</svg>");
  Renderer renderer;
  renderer.draw(document);
  const Entity circle = document.querySelector("circle")->unsafeEntityHandle().entity();
  document.querySelector("circle")->remove();
  EXPECT_FALSE(document.unsafeRegistry().valid(circle));
  return document;
}

// The instance keeps its copy of the removed circle until the next frame. Both queries style the
// instance before that.
TEST(SVGDocument, TextQueryAfterRemovingInstancedEmptyElement) {
  SVGDocument document = RemoveInstancedCircle(R"(<text y="9">a<use href="#group"/></text>)");
  std::ignore = document.querySelector("text")->cast<SVGTextElement>().inkBoundingBox();
}

TEST(SVGDocument, PathLengthQueryAfterRemovingInstancedEmptyElement) {
  SVGDocument document = RemoveInstancedCircle(R"(<use href="#group"/>)");
  EXPECT_EQ(document.querySelector("rect")->cast<SVGRectElement>().computedPathLength(), 22);
}

TEST(SVGDocument, TransformOfInstanceOfRemovedElement) {
  SVGDocument document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg" width="20" height="20">)"
               "<style>g { transform: translate(1px, 2px) }</style>"
               R"(<g id="outer"><g id="inner"/></g><use href="#outer"/></svg>)");
  Renderer renderer;
  renderer.draw(document);
  Registry& registry = document.unsafeRegistry();
  const Entity inner = document.querySelector("#inner")->unsafeEntityHandle().entity();
  Entity instance = entt::null;
  for (const auto& [entity, shadow] : registry.view<components::ShadowEntityComponent>().each()) {
    if (shadow.lightEntity == inner) {
      instance = entity;
    }
  }
  ASSERT_THAT(instance, testing::Ne(Entity(entt::null)));
  EXPECT_THAT(
      components::LayoutSystem().getEntityFromParentTransform(EntityHandle(registry, instance)),
      TransformEq(Transform2d::Translate(1, 2)));

  document.querySelector("#inner")->remove();
  ASSERT_FALSE(registry.valid(inner));
  // Rules no longer match the instance, so it does not have the transform either.
  EXPECT_THAT(
      components::LayoutSystem().getEntityFromParentTransform(EntityHandle(registry, instance)),
      TransformIsIdentity());
}

/// A document with a group that \p user refers to. The group has a `<wrapper>` element with
/// \p contents, either parsed or created through the XML node API.
SVGDocument WrapperInReferencedContent(std::string_view user, std::string_view contents, bool raw) {
  const std::string inner(contents);
  SVGDocument document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg" width="20" height="20"><defs>)"
               R"(<g id="group"><rect width="5" height="6" fill="red"/>)" +
               (raw ? "<g id=\"wrapped\">" + inner + "</g>" : "<wrapper>" + inner + "</wrapper>") +
               R"(</g><pattern id="p" width="9" height="9" patternUnits="userSpaceOnUse">)"
               R"(<use href="#group"/></pattern></defs>)" +
               std::string(user) + "</svg>");
  if (raw) {
    xml::XMLDocument xmlDocument = document.xmlDocument();
    xml::XMLNode group =
        xml::XMLNode::TryCast(document.querySelector("#group")->unsafeEntityHandle()).value();
    xml::XMLNode wrapped =
        xml::XMLNode::TryCast(document.querySelector("#wrapped")->unsafeEntityHandle()).value();
    xml::XMLNode wrapper = xml::XMLNode::CreateElementNode(xmlDocument, "wrapper");
    group.insertBefore(wrapper, wrapped);
    while (const auto child = wrapped.firstChild()) {
      wrapper.appendChild(*child);
    }
    wrapped.remove();
  }
  return document;
}

// An unknown element has no transform, also if it was inserted through the XML node API. It and its
// contents are not drawn, and the rest of the referenced content is.
TEST(SVGDocument, ReferencedContentWithRawXmlElement) {
  struct User {
    std::string_view markup;
    Box2d bounds;
  };
  const User users[] = {
      {R"(<use id="user" href="#group" x="3" y="4"/>)", Box2d({3, 4}, {8, 10})},
      {R"x(<use id="user" href="#group" transform="translate(3 4)"/>)x", Box2d({0, 0}, {5, 6})},
      {R"x(<rect id="user" width="18" height="18" fill="url(#p)"/>)x", Box2d({0, 0}, {18, 18})},
  };
  const auto draw = [](SVGDocument& document) {
    Renderer renderer;
    renderer.draw(document);
    return renderer.takeSnapshot();
  };
  SVGDocument blank =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg" width="20" height="20"/>)");
  const RendererBitmap blankBitmap = draw(blank);
  auto anyDifference = editor::tests::PixelmatchIdentityParams();
  anyDifference.maxMismatchedPixels = std::numeric_limits<int>::max();

  for (const User& user : users) {
    for (const std::string_view contents : {"", R"(<circle cx="8" cy="8" r="3" fill="blue"/>)"}) {
      SCOPED_TRACE(testing::Message() << user.markup << " contents " << contents);
      SVGDocument document = WrapperInReferencedContent(user.markup, contents, /*raw=*/true);
      SVGDocument parsed = WrapperInReferencedContent(user.markup, contents, /*raw=*/false);
      EXPECT_THAT(document.querySelector("#user")->cast<SVGGraphicsElement>().getBBox(),
                  Eq(user.bounds));
      EXPECT_THAT(DonnerController(document).findIntersecting(Vector2d(4, 5)),
                  Optional(ElementIdEq("user")));

      const RendererBitmap actual = draw(document);
      int drawnPixels = 0;
      editor::tests::CompareBitmapToBitmap(actual, blankBitmap,
                                           "raw_xml_element_in_referenced_content_not_blank",
                                           anyDifference, &drawnPixels);
      EXPECT_GT(drawnPixels, 0);
      editor::tests::CompareBitmapToBitmap(actual, draw(parsed),
                                           "raw_xml_element_in_referenced_content",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }
}

/// Number of instances whose light element was destroyed.
int CountStaleInstances(SVGDocument& document) {
  Registry& registry = document.unsafeRegistry();
  int count = 0;
  for (const auto& [entity, shadow] : registry.view<components::ShadowEntityComponent>().each()) {
    count += registry.valid(shadow.lightEntity) ? 0 : 1;
  }
  return count;
}

// Nothing is queried between the removals and the next frame.
TEST(SVGDocument, DrawAfterRemovingShapeAndItsPaintContent) {
  for (const std::string_view removed : {"pattern", "mask", "marker"}) {
    SCOPED_TRACE(removed);
    SVGDocument document = ParseSVG(
        R"x(<svg xmlns="http://www.w3.org/2000/svg" width="20" height="20">)x"
        "<style>rect:empty { stroke-width: 2 }</style>"
        R"x(<pattern id="p" width="4" height="4"><rect width="2" height="2"/></pattern>)x"
        R"x(<mask id="m"><rect width="9" height="9"/></mask>)x"
        R"x(<marker id="k"><rect width="2" height="2"/></marker>)x"
        R"x(<path d="M0 0H5V6" fill="url(#p)" mask="url(#m)" marker-start="url(#k)"/></svg>)x");
    Renderer renderer;
    renderer.draw(document);
    document.querySelector("path")->remove();
    document.querySelector(removed)->remove();
    EXPECT_GT(CountStaleInstances(document), 0);
    renderer.draw(document);
    EXPECT_EQ(CountStaleInstances(document), 0);
  }
}

// The other shape still has its own instances, and the frame is the same as for a new document.
TEST(SVGDocument, DrawAfterRemovingOneOfTwoShapesWithTheSamePaintContent) {
  const std::string removed =
      R"x(<path d="M12 0H17V6Z" fill="url(#p)" mask="url(#m)" marker-start="url(#k)"/>)x";
  const auto source = [](std::string_view shape) {
    return R"x(<svg xmlns="http://www.w3.org/2000/svg" width="20" height="20">)x"
           R"x(<pattern id="p" width="4" height="4" patternUnits="userSpaceOnUse">)x"
           R"x(<rect width="2" height="2" fill="red"/></pattern>)x"
           R"x(<mask id="m"><rect width="20" height="5" fill="white"/></mask>)x"
           R"x(<marker id="k"><rect width="2" height="2" fill="blue"/></marker>)x" +
           std::string(shape) +
           R"x(<path d="M2 1H9V8Z" fill="url(#p)" mask="url(#m)" marker-start="url(#k)"/></svg>)x";
  };
  const auto draw = [](SVGDocument& document) {
    Renderer renderer;
    renderer.draw(document);
    return renderer.takeSnapshot();
  };
  const auto countInstances = [](SVGDocument& document) {
    return document.unsafeRegistry().view<components::ShadowEntityComponent>().size();
  };

  SVGDocument document = ParseSVG(source(removed));
  const RendererBitmap before = draw(document);
  document.querySelector("path")->remove();
  const RendererBitmap after = draw(document);

  SVGDocument fresh = ParseSVG(source(""));
  const RendererBitmap expected = draw(fresh);
  // The removed shape was visible, so the comparison after it can fail.
  auto anyDifference = editor::tests::PixelmatchIdentityParams();
  anyDifference.maxMismatchedPixels = std::numeric_limits<int>::max();
  int removedShapePixels = 0;
  editor::tests::CompareBitmapToBitmap(before, expected, "shared_paint_content_before_removal",
                                       anyDifference, &removedShapePixels);
  EXPECT_GT(removedShapePixels, 0);
  editor::tests::CompareBitmapToBitmap(after, expected, "shared_paint_content_after_removal",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_EQ(countInstances(document), countInstances(fresh));
}

// The users of the mask are inside it, so one edit removes the mask and its users.
TEST(SVGDocument, DrawAfterSourceEditRemovesMaskWithItsUsers) {
  const std::string mask =
      R"x(<mask id="e1" class="a"><marker id="e2" markerWidth="4" markerHeight="4">)x"
      R"x(<a id="e3" mask="url(#e1)"></a><defs id="e4"></defs></marker>)x"
      R"x(<rect id="e5" width="8" height="6" mask="url(#e1)"></rect></mask>)x";
  const std::string source =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 20 20"><style></style>)" + mask +
      "</svg>";
  for (const std::string_view replacement : {"", R"(<rect width="3" height="3"/>)"}) {
    for (const bool queryFirst : {false, true}) {
      SCOPED_TRACE(testing::Message() << replacement << " query " << queryFirst);
      SVGDocument document = ParseSVG(source);
      document.setCanvasSize(20, 20);
      Renderer renderer;
      renderer.draw(document);
      renderer.draw(document);
      const std::size_t start = source.find(mask);
      const auto edit = document.applySourceEdit(xml::XMLEditIntent{
          .range = {FileOffset::Offset(start), FileOffset::Offset(start + mask.size())},
          .replacement = replacement,
          .sourceVersion = document.sourceVersion()});
      ASSERT_TRUE(edit.applied);
      EXPECT_GT(CountStaleInstances(document), 0);
      if (queryFirst) {
        std::ignore = document.svgElement().getComputedStyle();
      }
      renderer.draw(document);
      EXPECT_EQ(CountStaleInstances(document), 0);
    }
  }
}

/// Whole-document invalidation observed after a typed text edit on a built render tree.
struct TextEditInvalidation {
  bool fullRebuild = false;
  bool fullStyleRecompute = false;
  bool siblingStyleRetained = false;
  std::optional<PaintServer> siblingFill;  ///< `#r` fill computed after the edit.

  bool operator==(const TextEditInvalidation& other) const = default;

  friend std::ostream& operator<<(std::ostream& os, const TextEditInvalidation& value) {
    return os << "{fullRebuild=" << value.fullRebuild
              << ", fullStyleRecompute=" << value.fullStyleRecompute
              << ", siblingStyleRetained=" << value.siblingStyleRetained << ", siblingFill=";
    if (value.siblingFill.has_value()) {
      os << *value.siblingFill;
    } else {
      os << "nullopt";
    }
    return os << "}";
  }
};

/// Apply the editor's text-typing sequence to `#t` after marking the render tree as built.
/// \p prepare runs on the parsed document first, before any style is computed.
TextEditInvalidation TypeTextIntoBuiltDocument(
    std::string_view svg, std::string_view typed,
    const std::function<void(SVGDocument&)>& prepare = {}) {
  SVGDocument document = ParseSVG(svg);
  if (prepare) {
    prepare(document);
  }
  SVGElement text = document.querySelector("#t").value();
  SVGElement sibling = document.querySelector("#r").value();
  std::ignore = sibling.getComputedStyle();
  auto& renderState = EnsureRenderTreeState(document.registry());
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
  document.registry().clear<components::DirtyFlagsComponent>();

  const xml::ApplySourceEditResult result = document.setElementTextContent(text, typed);
  EXPECT_TRUE(result.applied) << svg;
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  text.cast<SVGTextContentElement>().setTextContent(typed);

  TextEditInvalidation invalidation{
      .fullRebuild = renderState.needsFullRebuild,
      .fullStyleRecompute = renderState.needsFullStyleRecompute,
      .siblingStyleRetained = sibling.entityHandle().all_of<components::ComputedStyleComponent>(),
  };
  invalidation.siblingFill = sibling.getComputedStyle().fill.get();
  return invalidation;
}

TEST(SVGDocument, TypedTextWithoutEmptySelectorKeepsIncrementalInvalidation) {
  const PaintServer kRed = PaintServer::Solid(css::Color(css::RGBA(0xFF, 0, 0, 0xFF)));
  for (const std::string_view initial : {R"(<text id="t"/>)", R"(<text id="t">S</text>)"}) {
    SCOPED_TRACE(initial);
    const std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg">
      <style>rect { fill: red } text:first-child + rect { opacity: .5 }</style>
      <rect id="r" width="10" height="10"/>)" +
                            std::string(initial) + "</svg>";
    EXPECT_THAT(TypeTextIntoBuiltDocument(svg, "SVG"),
                Eq(TextEditInvalidation{.siblingStyleRetained = true, .siblingFill = kRed}));
  }
}

TEST(SVGDocument, TypedTextReplacingRawTextChildrenKeepsIncrementalInvalidation) {
  const PaintServer kRed = PaintServer::Solid(css::Color(css::RGBA(0xFF, 0, 0, 0xFF)));
  constexpr std::string_view kSvg = R"(<svg xmlns="http://www.w3.org/2000/svg">
    <style>rect { fill: red }</style><rect id="r" width="10" height="10"/><text id="t">seed</text>
  </svg>)";
  // An incremental source edit retains the text's Data and CDATA children, which the typed setter
  // then discards; removing them must not count as a structural edit.
  const auto materializeRawText = [](SVGDocument& document) {
    const auto changed = ReplaceInSource(document, R"(<text id="t">seed</text>)",
                                         R"(<text id="t">word<![CDATA[other]]></text>)");
    ASSERT_TRUE(changed.applied);
    ASSERT_THAT(changed.diagnostic, Eq(std::nullopt));
    const std::optional<xml::XMLNode> text =
        xml::XMLNode::TryCast(document.querySelector("#t")->unsafeEntityHandle());
    ASSERT_THAT(text, Optional(testing::_));
    const std::optional<xml::XMLNode> firstChild = text->firstChild();
    EXPECT_THAT(firstChild ? std::optional(firstChild->type()) : std::nullopt,
                Optional(xml::XMLNode::Type::Data))
        << "the edit must retain raw text children";
  };
  EXPECT_THAT(TypeTextIntoBuiltDocument(kSvg, "SVG", materializeRawText),
              Eq(TextEditInvalidation{.siblingStyleRetained = true, .siblingFill = kRed}));
}

TEST(SVGDocument, TypedTextEmptinessChangeRestylesEmptySelectorDocuments) {
  const PaintServer kBlack = PaintServer::Solid(css::Color(css::RGBA(0, 0, 0, 0xFF)));
  const PaintServer kRed = PaintServer::Solid(css::Color(css::RGBA(0xFF, 0, 0, 0xFF)));
  for (const auto& [rule, fill] :
       {std::pair<std::string_view, PaintServer>{"text:empty + rect { fill: red }", kBlack},
        std::pair<std::string_view, PaintServer>{"svg:has(text:not(:empty)) rect { fill: red }",
                                                 kRed}}) {
    SCOPED_TRACE(rule);
    const std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg"><style>)" +
                            std::string(rule) +
                            R"(</style><text id="t"/><rect id="r" width="10" height="10"/></svg>)";
    EXPECT_THAT(TypeTextIntoBuiltDocument(svg, "SVG"),
                Eq(TextEditInvalidation{
                    .fullRebuild = true, .fullStyleRecompute = true, .siblingFill = fill}));
  }
}

TEST(SVGDocument, QuerySelectorSkipsRetainedRawTextAndComments) {
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="t">seed</text></svg>)");
  auto changed = ReplaceInSource(document, "<text id=\"t\">seed</text>",
                                 "<text id=\"t\">word<![CDATA[other]]><!--c--></text>");
  ASSERT_THAT(changed.diagnostic, Eq(std::nullopt));
  auto text = document.querySelector("#t").value();
  ASSERT_THAT(QueriedId(text.querySelector("*")), Eq(std::nullopt));
  EXPECT_THAT(QueriedId(text.querySelector(":defined")), Eq(std::nullopt));
  changed = ReplaceInSource(document, "word<![CDATA[other]]><!--c-->",
                            "word<![CDATA[other]]><!--c--><tspan id=\"real\"/>");
  ASSERT_THAT(changed.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(text.querySelector("*")->id(), Eq("real"));
  EXPECT_THAT(text.querySelector(":defined")->id(), Eq("real"));
}

TEST(SVGDocument, ApplySourceEditProjectsTextMutation) {
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="label">hello</text></svg>)");
  SVGElement text = document.querySelector("#label").value();
  const std::size_t valueOffset = document.source().find("hello");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 5)},
      .replacement = "world",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  const auto& textComponent = text.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(textComponent.text, "world");
  ASSERT_EQ(textComponent.textChunks.size(), 1u);
  EXPECT_EQ(textComponent.textChunks[0], "world");
}

TEST(SVGDocument, ApplySourceEditProjectsCDataTextMutation) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="label"><![CDATA[hello]]></text></svg>)");
  SVGElement text = document.querySelector("#label").value();
  const std::size_t valueOffset = document.source().find("hello");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 5)},
      .replacement = "world",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  const auto& textComponent = text.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(textComponent.text, "world");
  EXPECT_THAT(textComponent.textChunks, testing::ElementsAre(RcString("world")));
}

TEST(SVGDocument, ApplySourceEditRejectsTextMutationOnNonTextElement) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><custom id="custom">hello</custom></svg>)");
  const std::size_t valueOffset = document.source().find("hello");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 5)},
      .replacement = "world",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("not SVG text or style content"));
  EXPECT_THAT(document.source(), testing::HasSubstr(">world</custom>"));
}

TEST(SVGDocument, TextProjectionPreservesChunkBoundariesAroundChildElements) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <text id="label">one<tspan>two</tspan>three<![CDATA[four]]></text>
      <text id="leading-child"><tspan/>tail</text>
      <text id="adjacent-children"><tspan/>middle<tspan/>tail</text>
    </svg>
  )");

  SVGElement label = document.querySelector("#label").value();
  const auto& labelText = label.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(labelText.text, "onethreefour");
  EXPECT_THAT(labelText.textChunks, testing::ElementsAre(RcString("one"), RcString("threefour")));

  SVGElement leadingChild = document.querySelector("#leading-child").value();
  const auto& leadingText = leadingChild.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(leadingText.text, "tail");
  EXPECT_THAT(leadingText.textChunks, testing::ElementsAre(RcString(""), RcString("tail")));

  SVGElement adjacentChildren = document.querySelector("#adjacent-children").value();
  const auto& adjacentText = adjacentChildren.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(adjacentText.text, "middletail");
  EXPECT_THAT(adjacentText.textChunks,
              testing::ElementsAre(RcString(""), RcString("middle"), RcString("tail")));
}

TEST(SVGDocument, ApplySourceEditProjectsStyleMutationWithSourceMap) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="style">rect { fill: red; }</style>
      <rect/>
    </svg>
  )");
  SVGElement style = document.querySelector("#style").value();
  const std::size_t valueOffset = document.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "blue",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  const auto& stylesheet = style.entityHandle().get<components::StylesheetComponent>();
  EXPECT_EQ(stylesheet.stylesheet.rules().size(), 1u);
  const std::optional<xml::XMLNode> styleNode = xml::XMLNode::TryCast(style.entityHandle());
  ASSERT_TRUE(styleNode.has_value());
  const std::optional<SourceRange> textLocation = styleNode->getValueLocation();
  ASSERT_TRUE(textLocation.has_value());
  ASSERT_TRUE(styleNode->value().has_value());
  EXPECT_EQ(textLocation->end.offset.value() - textLocation->start.offset.value(),
            styleNode->value()->size());
  EXPECT_FALSE(stylesheet.sourceMap.empty());
  const std::optional<SVGStyleRuleAtSourceOffset> editedRule =
      FindStyleRuleAtSourceOffset(document, valueOffset);
  ASSERT_TRUE(editedRule.has_value());
  EXPECT_EQ(editedRule->stylesheetEntity, style.unsafeEntityHandle().entity());
}

TEST(SVGDocument, ASourceEditReusesTheUnchangedStylesheetRule) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="style">rect{fill:red}
      .unchanged-suffix-with-a-long-selector-name{stroke:blue}</style>
      <rect/>
    </svg>
  )");
  const auto style = document.querySelector("#style").value();
  const auto& sheet = style.entityHandle().get<components::StylesheetComponent>();
  const auto suffixClass = [](const css::Stylesheet& css) -> const RcString& {
    const auto& chain = css.rules()[1].selector.entries.front();
    return std::get<css::ClassSelector>(chain.entries.front().compoundSelector.entries.front())
        .name;
  };
  ASSERT_THAT(sheet.stylesheet.rules(), testing::SizeIs(2));
  const RcString before = suffixClass(sheet.stylesheet);
  const auto oldSuffix = sheet.stylesheet.rules()[1].ruleSourceRange.start.offset.value();
  const auto offset = document.source().find("red");
  ASSERT_NE(offset, std::string_view::npos);
  const auto edited = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + 3)},
      .replacement = "purple",
      .sourceVersion = document.sourceVersion(),
  });
  EXPECT_THAT(edited.applied, testing::IsTrue());
  EXPECT_THAT(edited.diagnostic, Eq(std::nullopt));
  ASSERT_THAT(sheet.stylesheet.rules(), testing::SizeIs(2));
  EXPECT_EQ(suffixClass(sheet.stylesheet).data(), before.data());
  EXPECT_EQ(sheet.stylesheet.rules()[1].ruleSourceRange.start.offset, oldSuffix + 3);
  EXPECT_THAT(sheet.stylesheet.rules()[0].declarations.front().values.front().toCssText(),
              Eq("purple"));
}

TEST(SVGDocument, StyleProjectionCombinesDataAndCDataTextChildren) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="style">rect { fill: red; }<![CDATA[circle { fill: blue; }]]></style>
      <rect/>
      <circle/>
    </svg>
  )");
  SVGElement style = document.querySelector("#style").value();

  const auto& stylesheet = style.entityHandle().get<components::StylesheetComponent>();
  EXPECT_THAT(stylesheet.text, testing::HasSubstr("rect { fill: red; }"));
  EXPECT_THAT(stylesheet.text, testing::HasSubstr("circle { fill: blue; }"));
  EXPECT_EQ(stylesheet.stylesheet.rules().size(), 2u);
}

TEST(SVGDocument, StyleProjectionSkipsNonCssType) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="style" type="text/plain">rect { fill: red; }</style>
      <rect/>
    </svg>
  )");
  SVGElement style = document.querySelector("#style").value();

  const auto& stylesheet = style.entityHandle().get<components::StylesheetComponent>();
  EXPECT_FALSE(stylesheet.isCssType());
  EXPECT_TRUE(stylesheet.text.empty());
  EXPECT_TRUE(stylesheet.stylesheet.rules().empty());
}

TEST(SVGDocument, ApplySourceEditNonCssStyleMutationLeavesStylesheetEmpty) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="style" type="text/plain">rect { fill: red; }</style>
      <rect/>
    </svg>
  )");
  SVGElement style = document.querySelector("#style").value();
  const std::size_t valueOffset = document.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "blue",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, xml::ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::HasSubstr("blue"));
  const auto& stylesheet = style.entityHandle().get<components::StylesheetComponent>();
  EXPECT_FALSE(stylesheet.isCssType());
  EXPECT_TRUE(stylesheet.text.empty());
  EXPECT_TRUE(stylesheet.stylesheet.rules().empty());
}

TEST(SVGDocument, StyleProjectionHandlesEmptyCssStyleElement) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="empty-style"></style>
      <rect/>
    </svg>
  )");
  SVGElement style = document.querySelector("#empty-style").value();

  EXPECT_EQ(style.entityHandle().try_get<components::StylesheetComponent>(), nullptr);
  EXPECT_EQ(style.cast<SVGStyleElement>().textContent(), "");
}

TEST(SVGDocument, WhitespaceInSvgElementCanBeEditedInTheSource) {
  auto document =
      ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'>\n<rect/><svg>\t<rect/></svg></svg>");

  for (const std::string_view space : {"\n", "\t"}) {
    SCOPED_TRACE(space == "\n" ? "root" : "nested");
    const auto result = ReplaceInSource(document, space, "  ");

    EXPECT_TRUE(result.applied);
    EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  }
}

TEST(SVGDocument, StyleProjectionRejectsElementChildren) {
  parser::SVGParser::Options options;
  options.disableUserAttributes = false;

  ParseWarningSink disabled = ParseWarningSink::Disabled();
  auto result = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><style><rect/></style></svg>)", disabled, options);

  EXPECT_THAT(result, ParseErrorIs(testing::HasSubstr("Unexpected <style> element contents")));
}

TEST(SVGDocument, ApplySourceEditProjectsSubtreeReplacement) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="group"><rect id="old"/></g>
    </svg>
  )");
  const std::size_t editStart = document.source().find(R"(<rect id="old"/>)");
  const std::size_t editEnd = document.source().find("</g>");
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = R"(<circle id="new"/>)",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#old"), Eq(std::nullopt));
  ASSERT_THAT(document.querySelector("#new"), Optional(ElementIdEq("new")));
  EXPECT_EQ(document.querySelector("#new")->type(), ElementType::Circle);
}

TEST(SVGDocument, ApplySourceEditProjectsSubtreeElementFamilies) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="group"><old/></g>
    </svg>
  )");
  const std::size_t editStart = document.source().find("<old/>");
  const std::size_t editEnd = document.source().find("</g>");
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement =
          R"(<a id="anchor"><tspan id="anchor-tspan">link</tspan></a><clipPath id="clip"><rect id="clip-rect"/></clipPath><defs id="defs"/><ellipse id="ellipse"/><filter id="filter"><feGaussianBlur id="blur"/></filter><line id="line"/><polygon id="polygon"/><polyline id="polyline"/>)",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, xml::ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));

  ASSERT_THAT(document.querySelector("#anchor"), Optional(ElementIdEq("anchor")));
  EXPECT_EQ(document.querySelector("#anchor")->type(), ElementType::A);
  EXPECT_TRUE(
      document.querySelector("#anchor")->entityHandle().all_of<components::TextComponent>());
  ASSERT_THAT(document.querySelector("#anchor-tspan"), Optional(ElementIdEq("anchor-tspan")));
  EXPECT_EQ(document.querySelector("#anchor-tspan")->type(), ElementType::TSpan);

  ASSERT_THAT(document.querySelector("#clip"), Optional(ElementIdEq("clip")));
  EXPECT_EQ(document.querySelector("#clip")->type(), ElementType::ClipPath);
  EXPECT_TRUE(
      document.querySelector("#clip")->entityHandle().all_of<components::ClipPathComponent>());
  const auto& clipBehavior =
      document.querySelector("#clip")->entityHandle().get<components::RenderingBehaviorComponent>();
  EXPECT_EQ(clipBehavior.behavior, components::RenderingBehavior::Nonrenderable);
  EXPECT_FALSE(clipBehavior.inheritsParentTransform);

  ASSERT_THAT(document.querySelector("#defs"), Optional(ElementIdEq("defs")));
  EXPECT_EQ(document.querySelector("#defs")->type(), ElementType::Defs);
  EXPECT_EQ(document.querySelector("#defs")
                ->entityHandle()
                .get<components::RenderingBehaviorComponent>()
                .behavior,
            components::RenderingBehavior::Nonrenderable);

  ASSERT_THAT(document.querySelector("#filter"), Optional(ElementIdEq("filter")));
  EXPECT_EQ(document.querySelector("#filter")->type(), ElementType::Filter);
  EXPECT_TRUE(
      document.querySelector("#filter")->entityHandle().all_of<components::FilterComponent>());
  EXPECT_EQ(document.querySelector("#filter")
                ->entityHandle()
                .get<components::RenderingBehaviorComponent>()
                .behavior,
            components::RenderingBehavior::Nonrenderable);

  ASSERT_THAT(document.querySelector("#blur"), Optional(ElementIdEq("blur")));
  EXPECT_EQ(document.querySelector("#blur")->type(), ElementType::FeGaussianBlur);
  EXPECT_TRUE(document.querySelector("#blur")
                  ->entityHandle()
                  .all_of<components::FilterPrimitiveComponent>());
  EXPECT_TRUE(document.querySelector("#blur")
                  ->entityHandle()
                  .all_of<components::FEGaussianBlurComponent>());
  EXPECT_EQ(document.querySelector("#blur")
                ->entityHandle()
                .get<components::RenderingBehaviorComponent>()
                .behavior,
            components::RenderingBehavior::Nonrenderable);

  EXPECT_EQ(document.querySelector("#ellipse")->type(), ElementType::Ellipse);
  EXPECT_EQ(document.querySelector("#line")->type(), ElementType::Line);
  EXPECT_EQ(document.querySelector("#polygon")->type(), ElementType::Polygon);
  EXPECT_EQ(document.querySelector("#polyline")->type(), ElementType::Polyline);
}

// Renaming an element's opening tag in source builds the element type the new name names, as the
// parser would, without a document reparse.
TEST(SVGDocument, ApplySourceEditOpeningTagRenameBuildsTypedElement) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><custom id="shape" width="4" height="2"/>)"
      R"(<rect id="sibling"/></svg>)");
  ASSERT_EQ(document.querySelector("#shape")->type(), ElementType::Unknown);
  const Entity sibling = document.querySelector("#sibling")->entityHandle().entity();
  const std::size_t openNameOffset = document.source().find("custom");
  ASSERT_NE(openNameOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range =
          SourceRange{FileOffset::Offset(openNameOffset), FileOffset::Offset(openNameOffset + 6)},
      .replacement = "rect",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(result.scope, xml::ReparseScope::OpeningTag);
  ASSERT_THAT(document.querySelector("#shape"), Optional(ElementIdEq("shape")));
  ASSERT_EQ(document.querySelector("#shape")->type(), ElementType::Rect);
  EXPECT_EQ(document.querySelector("#shape")->cast<SVGRectElement>().width(), Lengthd(4));
  EXPECT_EQ(document.querySelector("#sibling")->entityHandle().entity(), sibling);
}

// The reported sequence: typing into `<ellipse` makes it an unknown element, and undoing the
// keystroke must bring the ellipse back.
TEST(SVGDocument, ApplySourceEditOpeningTagRenameRoundTripRestoresElementType) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><ellipse id="e" cx="10" cy="5" rx="4" ry="2"/>)"
      R"(</svg>)");
  ASSERT_EQ(document.querySelector("#e")->type(), ElementType::Ellipse);
  const std::size_t insertOffset = document.source().find("lipse");
  ASSERT_NE(insertOffset, std::string_view::npos);

  xml::ApplySourceEditResult typed = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertOffset), FileOffset::Offset(insertOffset)},
      .replacement = "X",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_THAT(typed.diagnostic, Eq(std::nullopt));
  ASSERT_EQ(document.querySelector("#e")->type(), ElementType::Unknown);

  xml::ApplySourceEditResult undone = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertOffset), FileOffset::Offset(insertOffset + 1)},
      .replacement = "",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(undone.applied);
  EXPECT_THAT(undone.diagnostic, Eq(std::nullopt));
  ASSERT_THAT(document.querySelector("#e"), Optional(ElementIdEq("e")));
  ASSERT_EQ(document.querySelector("#e")->type(), ElementType::Ellipse);
  EXPECT_THAT(document.querySelector("#e")->cast<SVGEllipseElement>().rx(), Optional(Lengthd(4)));
}

// A namespace edit that moves elements into the SVG namespace builds them in place, as the parser
// would, at the edit's own incremental scope.
TEST(SVGDocument, NamespaceRebindBuildsTypedElementsIncrementally) {
  constexpr std::string_view kSource =
      "<svg xmlns='http://www.w3.org/2000/svg' xmlns:x='http://example.test/foreign'>"
      "<defs><rect id='swatch' width='8' height='12'/></defs>"
      "<x:image id='picture' width='8' height='12' href='picture.png'/>"
      "<x:use id='copy' href='#swatch'/>"
      "<x:linearGradient id='paint' x2='0.5'><x:stop id='stop' offset='1'/></x:linearGradient>"
      "</svg>";
  for (const bool throughSourceEdit : {false, true}) {
    SCOPED_TRACE(throughSourceEdit ? "applySourceEdit" : "setElementAttribute");
    auto document = ParseSVG(kSource);
    ASSERT_THAT(document.querySelector("#picture"), Optional(ElementIdEq("picture")));
    ASSERT_EQ(document.querySelector("#picture")->type(), ElementType::Unknown);
    ASSERT_THAT(document.querySelector("#swatch"), Optional(ElementIdEq("swatch")));
    const Entity picture = document.querySelector("#picture")->entityHandle().entity();
    const Entity swatch = document.querySelector("#swatch")->entityHandle().entity();

    const xml::ApplySourceEditResult result =
        throughSourceEdit
            ? ReplaceInSource(document, kForeignNamespaceUri, kSvgNamespaceUri)
            : document.setElementAttribute(
                  document.svgElement(), xml::XMLQualifiedNameRef("xmlns", "x"), kSvgNamespaceUri);

    EXPECT_TRUE(result.applied);
    EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
    EXPECT_EQ(result.scope, xml::ReparseScope::AttributeValue);
    ASSERT_EQ(document.querySelector("#picture")->type(), ElementType::Image);
    EXPECT_EQ(document.querySelector("#picture")->cast<SVGImageElement>().href(), "picture.png");
    ASSERT_THAT(document.querySelector("#copy"), Optional(ElementIdEq("copy")));
    ASSERT_EQ(document.querySelector("#copy")->type(), ElementType::Use);
    EXPECT_EQ(document.querySelector("#copy")->cast<SVGUseElement>().href(), "#swatch");
    ASSERT_THAT(document.querySelector("#paint"), Optional(ElementIdEq("paint")));
    ASSERT_EQ(document.querySelector("#paint")->type(), ElementType::LinearGradient);
    EXPECT_THAT(document.querySelector("#paint")->cast<SVGLinearGradientElement>().x2(),
                Optional(Lengthd(0.5)));
    ASSERT_THAT(document.querySelector("#stop"), Optional(ElementIdEq("stop")));
    EXPECT_EQ(document.querySelector("#stop")->type(), ElementType::Stop);
    EXPECT_EQ(document.querySelector("#picture")->entityHandle().entity(), picture);
    EXPECT_EQ(document.querySelector("#swatch")->entityHandle().entity(), swatch);
  }
}

TEST(SVGDocument, NamespaceRebindKeepsProjectedElementsIncremental) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' xmlns:x='http://example.test/foreign'>"
      "<x:rect id='shape' width='8' height='12'/></svg>");
  ASSERT_THAT(document.querySelector("#shape"), Optional(ElementIdEq("shape")));
  const Entity shape = document.querySelector("#shape")->entityHandle().entity();

  const xml::ApplySourceEditResult result =
      ReplaceInSource(document, kForeignNamespaceUri, kSvgNamespaceUri);

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(result.scope, xml::ReparseScope::AttributeValue);
  ASSERT_THAT(document.querySelector("#shape"), Optional(ElementIdEq("shape")));
  EXPECT_EQ(document.querySelector("#shape")->type(), ElementType::Rect);
  EXPECT_EQ(document.querySelector("#shape")->entityHandle().entity(), shape);
}

TEST(SVGDocument, SourceInsertedElementsAreBuiltIncrementally) {
  struct InsertionCase {
    std::string_view replacement;
    ElementType type;
  };
  for (const InsertionCase& insertion : {
           InsertionCase{"<rect id='new' width='4' height='4'/>", ElementType::Rect},
           InsertionCase{"<image id='new' width='4' height='4' href='picture.png'/>",
                         ElementType::Image},
           InsertionCase{"<use id='new' href='#swatch'/>", ElementType::Use},
           InsertionCase{"<linearGradient id='new'><stop offset='1'/></linearGradient>",
                         ElementType::LinearGradient},
           InsertionCase{"<radialGradient id='new'/>", ElementType::RadialGradient},
           InsertionCase{"<mask id='new'><rect width='4' height='4'/></mask>", ElementType::Mask},
           InsertionCase{"<marker id='new' markerWidth='4'/>", ElementType::Marker},
           InsertionCase{"<svg id='new' width='4' height='4'/>", ElementType::SVG},
       }) {
    SCOPED_TRACE(insertion.replacement);
    auto document = ParseSVG(
        R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="swatch"/><g id="host"><rect id="old"/><rect id="kept"/></g></svg>)");
    const Entity swatch = document.querySelector("#swatch")->entityHandle().entity();
    const Entity kept = document.querySelector("#kept")->entityHandle().entity();

    const xml::ApplySourceEditResult result =
        ReplaceInSource(document, R"(<rect id="old"/>)", insertion.replacement);

    EXPECT_TRUE(result.applied);
    EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
    EXPECT_EQ(result.scope, xml::ReparseScope::ElementSubtree);
    ASSERT_THAT(document.querySelector("#new"), Optional(ElementIdEq("new")));
    EXPECT_EQ(document.querySelector("#new")->type(), insertion.type);
    EXPECT_EQ(document.querySelector("#swatch")->entityHandle().entity(), swatch);
    EXPECT_EQ(document.querySelector("#kept")->entityHandle().entity(), kept);
  }
}

// A built `<title>`, `<desc>` or `<metadata>` element gets its text, as the parser gives it. A
// rebound element reads the text the parser kept as its node value.
TEST(SVGDocument, BuiltDescriptiveElementsKeepTheirText) {
  for (const DescriptiveCase& descriptive : kDescriptiveCases) {
    const std::string tag(descriptive.tag);
    SCOPED_TRACE(tag);

    auto inserted = ParseSVG(
        R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="host"><rect id="old"/></g></svg>)");
    const xml::ApplySourceEditResult insertion = ReplaceInSource(
        inserted, R"(<rect id="old"/>)", "<" + tag + " id='new'>Hello</" + tag + ">");
    EXPECT_TRUE(insertion.applied);
    EXPECT_EQ(insertion.scope, xml::ReparseScope::ElementSubtree);
    EXPECT_THAT(insertion.diagnostic, Eq(std::nullopt));
    ASSERT_THAT(inserted.querySelector("#new"), Optional(ElementIdEq("new")));
    ASSERT_EQ(inserted.querySelector("#new")->type(), descriptive.type);
    EXPECT_EQ(DescriptiveText(*inserted.querySelector("#new")), "Hello");

    auto rebound = ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' xmlns:x='http://example.test/foreign'><x:" + tag +
        " id='new'>Hello</x:" + tag + "></svg>");
    const xml::ApplySourceEditResult rebind = rebound.setElementAttribute(
        rebound.svgElement(), xml::XMLQualifiedNameRef("xmlns", "x"), kSvgNamespaceUri);
    EXPECT_TRUE(rebind.applied);
    EXPECT_EQ(rebind.scope, xml::ReparseScope::AttributeValue);
    EXPECT_THAT(rebind.diagnostic, Eq(std::nullopt));
    ASSERT_THAT(rebound.querySelector("#new"), Optional(ElementIdEq("new")));
    ASSERT_EQ(rebound.querySelector("#new")->type(), descriptive.type);
    EXPECT_EQ(DescriptiveText(*rebound.querySelector("#new")), "Hello");
  }
}

// Editing the text of a `<title>`, `<desc>` or `<metadata>` element updates its text, whether the
// parser built the element, a source insertion did, or a namespace rebind promoted it.
TEST(SVGDocument, DescriptiveTextFollowsTextEdits) {
  for (const DescriptiveCase& descriptive : kDescriptiveCases) {
    const std::string tag(descriptive.tag);
    SCOPED_TRACE(tag);
    const auto expectEditedText = [&](SVGDocument& document) {
      const xml::ApplySourceEditResult edit = ReplaceInSource(document, "Hello", "World");
      EXPECT_TRUE(edit.applied);
      EXPECT_EQ(edit.scope, xml::ReparseScope::TextNode);
      EXPECT_THAT(edit.diagnostic, Eq(std::nullopt));
      ASSERT_THAT(document.querySelector("#t"), Optional(ElementIdEq("t")));
      ASSERT_EQ(document.querySelector("#t")->type(), descriptive.type);
      EXPECT_EQ(DescriptiveText(*document.querySelector("#t")), "World");
    };

    {
      SCOPED_TRACE("parsed");
      auto document = ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><" + tag +
                               " id='t'>Hello</" + tag + "></svg>");
      expectEditedText(document);
    }
    {
      SCOPED_TRACE("inserted");
      auto document =
          ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><g><rect id="old"/></g></svg>)");
      ASSERT_TRUE(ReplaceInSource(document, R"(<rect id="old"/>)",
                                  "<" + tag + " id='t'>Hello</" + tag + ">")
                      .applied);
      expectEditedText(document);
    }
    {
      SCOPED_TRACE("rebound");
      auto document = ParseSVG(
          "<svg xmlns='http://www.w3.org/2000/svg' xmlns:x='http://example.test/foreign'><x:" +
          tag + " id='t'>Hello</x:" + tag + "></svg>");
      ASSERT_TRUE(document
                      .setElementAttribute(document.svgElement(),
                                           xml::XMLQualifiedNameRef("xmlns", "x"), kSvgNamespaceUri)
                      .applied);
      expectEditedText(document);
    }
  }
}

// A subtree reparse that keeps a `<title>`, `<desc>` or `<metadata>` element, as the edit's target
// or as a descendant kept by its id, updates the element's text in place, as a fresh parse would.
TEST(SVGDocument, SubtreeReparseUpdatesKeptDescriptiveText) {
  struct SubtreeEdit {
    const char* label;
    const char* content;      //!< Element content before the edit.
    const char* needle;       //!< Source text to replace, with `TAG` for the tag name.
    const char* replacement;  //!< Replacement, with `TAG` for the tag name.
    const char* expected;     //!< Text a fresh parse of the edited source gives.
  };
  const SubtreeEdit kEdits[] = {
      {"kept by id", "Hello", "<TAG id='t'>Hello</TAG>", "<TAG id='t'>World</TAG><rect/>", "World"},
      {"kept by id, last chunk unchanged", "first<!--c-->last",
       "<TAG id='t'>first<!--c-->last</TAG>", "<TAG id='t'>new<!--c-->last</TAG><rect/>",
       "newlast"},
      {"CDATA text", "<![CDATA[Hello]]>", "Hello", "World", "World"},
      {"text before a comment", "first<!--c-->last", "first", "new", "newlast"},
      {"emptied CDATA", "<![CDATA[Hello]]>", "<![CDATA[Hello]]>", "", ""},
      {"kept by id, CDATA emptied", "<![CDATA[Hello]]>", "<TAG id='t'><![CDATA[Hello]]></TAG>",
       "<TAG id='t'></TAG><rect/>", ""},
  };
  const auto withTag = [](std::string text, const std::string& tag) {
    for (std::size_t at = text.find("TAG"); at != std::string::npos; at = text.find("TAG", at)) {
      text.replace(at, 3, tag);
    }
    return text;
  };

  for (const DescriptiveCase& descriptive : kDescriptiveCases) {
    const std::string tag(descriptive.tag);
    for (const SubtreeEdit& subtreeEdit : kEdits) {
      SCOPED_TRACE(tag + ": " + subtreeEdit.label);
      auto document = ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><g id='host'><" + tag +
                               " id='t'>" + subtreeEdit.content + "</" + tag + "></g></svg>");
      ASSERT_THAT(document.querySelector("#t"), Optional(ElementIdEq("t")));
      const Entity kept = document.querySelector("#t")->entityHandle().entity();

      const xml::ApplySourceEditResult edit = ReplaceInSource(
          document, withTag(subtreeEdit.needle, tag), withTag(subtreeEdit.replacement, tag));
      EXPECT_TRUE(edit.applied);
      EXPECT_EQ(edit.scope, xml::ReparseScope::ElementSubtree);
      EXPECT_THAT(edit.diagnostic, Eq(std::nullopt));
      ASSERT_THAT(document.querySelector("#t"), Optional(ElementIdEq("t")));
      EXPECT_EQ(document.querySelector("#t")->entityHandle().entity(), kept);
      ASSERT_EQ(document.querySelector("#t")->type(), descriptive.type);
      EXPECT_EQ(DescriptiveText(*document.querySelector("#t")), subtreeEdit.expected);

      auto fresh = ParseSVG(document.source());
      ASSERT_THAT(fresh.querySelector("#t"), Optional(ElementIdEq("t")));
      EXPECT_EQ(DescriptiveText(*fresh.querySelector("#t")), subtreeEdit.expected);
    }
  }
}

// A `<title>`, `<desc>` or `<metadata>` text edit that the content-projection budget rejects keeps
// the element's old text and reservation, as projected `<text>` does, and reports an error.
TEST(SVGDocument, RejectedDescriptiveTextEditKeepsTheOldText) {
  const auto retainedBytes = [](const SVGDocument& document) {
    return document.registry()
        .ctx()
        .get<components::ParsedPayloadResourceBudget>()
        .securityStats()
        .retainedBytes;
  };
  const auto expectKeptText = [&](SVGDocument& document, const xml::ApplySourceEditResult& edit,
                                  ElementType type, std::size_t bytesBefore) {
    EXPECT_TRUE(edit.applied);
    ASSERT_TRUE(edit.diagnostic.has_value());
    EXPECT_THAT(edit.diagnostic->reason, testing::HasSubstr("content-projection budget"));
    ASSERT_THAT(document.querySelector("#t"), Optional(ElementIdEq("t")));
    ASSERT_EQ(document.querySelector("#t")->type(), type);
    EXPECT_EQ(DescriptiveText(*document.querySelector("#t")), "Hello");
    EXPECT_EQ(retainedBytes(document), bytesBefore);
  };

  for (const DescriptiveCase& descriptive : kDescriptiveCases) {
    const std::string tag(descriptive.tag);
    {
      SCOPED_TRACE(tag + ": payload budget");
      const std::string source =
          "<svg xmlns='http://www.w3.org/2000/svg'><" + tag + " id='t'>Hello</" + tag + "></svg>";
      parser::SVGParser::Options options;
      options.maximumParsedPayloadSize = retainedBytes(ParseSVG(source));
      auto document = ParseSVG(source, options);
      const std::size_t bytesBefore = retainedBytes(document);
      ASSERT_EQ(bytesBefore, options.maximumParsedPayloadSize);

      expectKeptText(document, ReplaceInSource(document, "Hello", "Hello, world"), descriptive.type,
                     bytesBefore);
    }
    {
      SCOPED_TRACE(tag + ": chunk limit");
      parser::SVGParser::Options options;
      options.maximumContentProjectionChunks = 1;
      auto document = ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><g id='host'><" + tag +
                                   " id='t'>Hello</" + tag + "></g></svg>",
                               options);
      const std::size_t bytesBefore = retainedBytes(document);

      expectKeptText(document,
                     ReplaceInSource(document, "<" + tag + " id='t'>Hello</" + tag + ">",
                                     "<" + tag + " id='t'>Hello<![CDATA[, world]]></" + tag + ">"),
                     descriptive.type, bytesBefore);
    }
  }
}

// A `<title>`, `<desc>` or `<metadata>` element that a source edit builds reports an error when the
// content-projection budget refuses its text, as an inserted `<text>` does, and stays empty, as a
// fresh parse leaves it.
TEST(SVGDocument, RejectedBuiltDescriptiveTextReportsAnError) {
  for (const DescriptiveCase& descriptive : kDescriptiveCases) {
    const std::string tag(descriptive.tag);
    SCOPED_TRACE(tag);
    parser::SVGParser::Options options;
    options.maximumContentProjectionChunks = 1;
    auto document = ParseSVG(
        R"(<svg xmlns="http://www.w3.org/2000/svg"><g><rect id="old"/></g></svg>)", options);

    const xml::ApplySourceEditResult insertion =
        ReplaceInSource(document, R"(<rect id="old"/>)",
                        "<" + tag + " id='t'>Hello<![CDATA[, world]]></" + tag + ">");
    EXPECT_TRUE(insertion.applied);
    ASSERT_TRUE(insertion.diagnostic.has_value());
    EXPECT_THAT(insertion.diagnostic->reason, testing::HasSubstr("content-projection budget"));
    ASSERT_THAT(document.querySelector("#t"), Optional(ElementIdEq("t")));
    ASSERT_EQ(document.querySelector("#t")->type(), descriptive.type);
    EXPECT_EQ(DescriptiveText(*document.querySelector("#t")), "");
  }
}

TEST(SVGDocument, SourceInsertedAnimationIsEnabledWithEitherParseOption) {
  for (const bool experimental : {false, true}) {
    SCOPED_TRACE(experimental ? "experimental enabled" : "experimental disabled");
    parser::SVGParser::Options options;
    options.enableExperimental = experimental;
    auto document = ParseSVG(
        R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="host"><rect id="old"/></g></svg>)",
        options);

    const xml::ApplySourceEditResult result = ReplaceInSource(
        document, R"(<rect id="old"/>)", "<set id='new' attributeName='opacity' to='0.5'/>");

    EXPECT_TRUE(result.applied);
    EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
    EXPECT_EQ(result.scope, xml::ReparseScope::ElementSubtree);
    ASSERT_THAT(document.querySelector("#new"), Optional(ElementIdEq("new")));
    EXPECT_EQ(document.querySelector("#new")->type(), ElementType::Set);
  }
}

// Each entry point that can move an element into the SVG namespace builds it in place.
TEST(SVGDocument, NamespaceMembershipEntryPointsBuildTypedElements) {
  constexpr std::string_view kDefaultNamespaceSource =
      "<svg xmlns='http://www.w3.org/2000/svg'><g id='host' xmlns='http://example.test/foreign'>"
      "<image id='target' width='4' height='4' href='picture.png'/></g></svg>";
  struct EntryPointCase {
    std::string_view name;
    std::string_view source;
    std::function<xml::ApplySourceEditResult(SVGDocument&)> edit;
    xml::ReparseScope scope;
  };
  const std::vector<EntryPointCase> cases = {
      {"removeElementAttribute of a default xmlns", kDefaultNamespaceSource,
       [](SVGDocument& document) {
         return document.removeElementAttribute(*document.querySelector("#host"),
                                                xml::XMLQualifiedNameRef("xmlns"));
       },
       xml::ReparseScope::OpeningTag},
      {"applySourceEdit of a default xmlns", kDefaultNamespaceSource,
       [](SVGDocument& document) {
         return ReplaceInSource(document, kForeignNamespaceUri, kSvgNamespaceUri);
       },
       xml::ReparseScope::AttributeValue},
      {"insertElement out of a foreign default namespace", kDefaultNamespaceSource,
       [](SVGDocument& document) {
         return document.insertElement(document.svgElement(), *document.querySelector("#target"));
       },
       xml::ReparseScope::ElementSubtree},
      {"setElementAttribute rebinding inside a foreign subtree",
       "<svg xmlns='http://www.w3.org/2000/svg' xmlns:x='http://example.test/foreign' "
       "xmlns:y='http://example.test/other'><x:wrapper id='host'><y:image id='target' width='4' "
       "height='4' href='picture.png'/></x:wrapper></svg>",
       [](SVGDocument& document) {
         return document.setElementAttribute(
             document.svgElement(), xml::XMLQualifiedNameRef("xmlns", "y"), kSvgNamespaceUri);
       },
       xml::ReparseScope::AttributeValue},
  };
  for (const EntryPointCase& entryPoint : cases) {
    SCOPED_TRACE(entryPoint.name);
    auto document = ParseSVG(entryPoint.source);
    ASSERT_THAT(document.querySelector("#target"), Optional(ElementIdEq("target")));
    ASSERT_EQ(document.querySelector("#target")->type(), ElementType::Unknown);
    const Entity target = document.querySelector("#target")->entityHandle().entity();

    const xml::ApplySourceEditResult result = entryPoint.edit(document);

    EXPECT_TRUE(result.applied);
    EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
    EXPECT_EQ(result.scope, entryPoint.scope);
    ASSERT_THAT(document.querySelector("#target"), Optional(ElementIdEq("target")));
    ASSERT_EQ(document.querySelector("#target")->type(), ElementType::Image);
    EXPECT_EQ(document.querySelector("#target")->cast<SVGImageElement>().href(), "picture.png");
    EXPECT_EQ(document.querySelector("#target")->entityHandle().entity(), target);
  }
}

// The projection builds every element type the parser builds, for a source insertion and for a
// namespace rebind, so adding an element type cannot leave the projection falling back to an
// unknown element.
TEST(SVGDocument, ProjectionBuildsEveryParserElementType) {
  for (const bool experimental : {false, true}) {
    parser::SVGParser::Options options;
    options.enableExperimental = experimental;
    [&]<typename... Types>(entt::type_list<Types...>) {
      (
          [&]<typename ElementT>() {
            const std::string tag(ElementT::Tag);
            SCOPED_TRACE(tag + (experimental ? " (experimental enabled)" : ""));
            constexpr bool kExperimentalType = [] {
              if constexpr (requires { ElementT::IsExperimental; }) {
                return ElementT::IsExperimental;
              } else {
                return false;
              }
            }();
            const ElementType expected =
                experimental || !kExperimentalType ? ElementT::Type : ElementType::Unknown;

            auto inserted = ParseSVG(
                R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="host"><rect id="old"/></g></svg>)",
                options);
            const xml::ApplySourceEditResult insertion =
                ReplaceInSource(inserted, R"(<rect id="old"/>)", "<" + tag + " id='new'/>");
            EXPECT_TRUE(insertion.applied);
            EXPECT_THAT(insertion.diagnostic, Eq(std::nullopt));
            EXPECT_EQ(insertion.scope, xml::ReparseScope::ElementSubtree);
            ASSERT_THAT(inserted.querySelector("#new"), Optional(ElementIdEq("new")));
            EXPECT_EQ(inserted.querySelector("#new")->type(), expected);
            // Found by position: the parser does not apply `id` to every type, such as feFuncA.
            auto reparsed = ParseSVG(inserted.source(), options);
            ASSERT_THAT(reparsed.querySelector("#host"), Optional(ElementIdEq("host")));
            const std::optional<SVGElement> freshElement =
                reparsed.querySelector("#host")->firstChild();
            ASSERT_THAT(freshElement, testing::Ne(std::nullopt));
            EXPECT_EQ(freshElement->type(), expected);

            auto rebound = ParseSVG(
                "<svg xmlns='http://www.w3.org/2000/svg' "
                "xmlns:x='http://example.test/foreign'><x:" +
                    tag + " id='new'/></svg>",
                options);
            const xml::ApplySourceEditResult rebind = rebound.setElementAttribute(
                rebound.svgElement(), xml::XMLQualifiedNameRef("xmlns", "x"), kSvgNamespaceUri);
            EXPECT_TRUE(rebind.applied);
            EXPECT_THAT(rebind.diagnostic, Eq(std::nullopt));
            EXPECT_EQ(rebind.scope, xml::ReparseScope::AttributeValue);
            ASSERT_THAT(rebound.querySelector("#new"), Optional(ElementIdEq("new")));
            EXPECT_EQ(rebound.querySelector("#new")->type(), expected);
          }.template operator()<Types>(),
          ...);
    }(AllSVGElements{});
  }
}

TEST(SVGDocument, SourceBackedElementAttributeHelpersUpdateSourceAndProjection) {
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red"/></svg>)");
  SVGElement rect = document.querySelector("#r").value();

  xml::ApplySourceEditResult setResult = document.setElementAttribute(rect, "fill", "green");
  EXPECT_TRUE(setResult.applied);
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("green")));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(fill="green")"));

  xml::ApplySourceEditResult removeResult = document.removeElementAttribute(rect, "fill");
  EXPECT_TRUE(removeResult.applied);
  EXPECT_FALSE(rect.hasAttribute("fill"));
  EXPECT_THAT(document.source(), testing::Not(testing::HasSubstr("fill=")));
}

TEST(SVGDocument, SourceBackedInlineSizeAttributeRoundTrips) {
  // SVG2 inline-size round-trips through source writeback: it is parsed as an attribute, readable
  // via getAttribute, updatable via setElementAttribute (patching the source), and removable.
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="t" inline-size="150">Hello world</text></svg>)");
  SVGElement text = document.querySelector("#t").value();

  EXPECT_THAT(text.getAttribute("inline-size"), Optional(Eq("150")));

  xml::ApplySourceEditResult setResult = document.setElementAttribute(text, "inline-size", "200");
  EXPECT_TRUE(setResult.applied);
  EXPECT_THAT(text.getAttribute("inline-size"), Optional(Eq("200")));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(inline-size="200")"));

  xml::ApplySourceEditResult removeResult = document.removeElementAttribute(text, "inline-size");
  EXPECT_TRUE(removeResult.applied);
  EXPECT_FALSE(text.hasAttribute("inline-size"));
  EXPECT_THAT(document.source(), testing::Not(testing::HasSubstr("inline-size=")));
}

TEST(SVGDocument, SourceBackedInvalidAttributeSetReportsProjectionDiagnostic) {
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" width="1"/></svg>)");
  SVGElement rect = document.querySelector("#r").value();

  xml::ApplySourceEditResult result = document.setElementAttribute(rect, "width", "not-a-length");

  EXPECT_TRUE(result.applied);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("Invalid length or percentage"));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(width="not-a-length")"));
}

// Typing through an invalid value in the source shows the initial value, and restoring the text
// restores the value.
TEST(SVGDocument, SourceEditThroughInvalidPresentationAttribute) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g fill="red"><rect id="r" fill="blue" width="4"/></g></svg>)");
  const std::string original(document.source());
  SVGRectElement rect = document.querySelector("#r")->cast<SVGRectElement>();
  const auto fill = [&]() { return rect.getComputedStyle().fill.get(); };
  const auto solid = [](css::RGBA color) {
    return Optional(PaintServer(PaintServer::Solid(css::Color(color))));
  };

  EXPECT_THAT(ReplaceInSource(document, "blue", "blu").diagnostic, Optional(testing::_));
  EXPECT_THAT(fill(), solid(css::RGBA(0, 0, 0, 255)));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("blu")));
  EXPECT_THAT(ReplaceInSource(document, R"(width="4")", R"(width="4zz")").diagnostic,
              Optional(testing::_));
  EXPECT_THAT(rect.computedWidth(), Eq(Lengthd(0)));

  EXPECT_THAT(ReplaceInSource(document, R"("blu")", R"("blue")").diagnostic, Eq(std::nullopt));
  EXPECT_THAT(ReplaceInSource(document, "4zz", "4").diagnostic, Eq(std::nullopt));
  EXPECT_THAT(fill(), solid(css::RGBA(0, 0, 255, 255)));
  EXPECT_THAT(rect.computedWidth(), Eq(Lengthd(4)));
  EXPECT_THAT(document.source(), Eq(original));
}

// A namespace declaration edit sets every attribute of the subtree again, which must give the state
// of a fresh parse.
TEST(SVGDocument, NamespaceEditKeepsTextPositions) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <text id="t" x="calc(20px)" y="20" rotate="calc(45)">A</text>
    </svg>)svg");
  const auto text = document.querySelector("#t")->cast<SVGTextElement>();
  ASSERT_THAT(text.xList(), testing::ElementsAre(Lengthd(20, Lengthd::Unit::Px)));

  EXPECT_THAT(document
                  .setElementAttribute(document.svgElement(),
                                       xml::XMLQualifiedNameRef("xmlns", "foo"), "urn:foo")
                  .diagnostic,
              Eq(std::nullopt));
  EXPECT_THAT(text.xList(), testing::ElementsAre(Lengthd(20, Lengthd::Unit::Px)));
  EXPECT_THAT(text.yList(), testing::ElementsAre(Lengthd(20)));
  EXPECT_THAT(text.rotateList(), testing::ElementsAre(45.0));
}

// A warning about an attribute that only the attribute parser reads does not end a namespace edit.
TEST(SVGDocument, NamespaceEditContinuesAfterTypedAttributeWarning) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:s="urn:other"><linearGradient id="g" gradientUnits="bad"/><s:rect id="r" width="4"/></svg>)");
  ASSERT_EQ(document.querySelector("#r")->type(), ElementType::Unknown);
  EXPECT_THAT(
      document
          .setElementAttribute(document.svgElement(), xml::XMLQualifiedNameRef("xmlns", "s"),
                               "http://www.w3.org/2000/svg")
          .diagnostic,
      Eq(std::nullopt));
  EXPECT_EQ(document.querySelector("#r")->type(), ElementType::Rect);
}

TEST(SVGDocument, ProgrammaticElementAttributeHelpersUseDomFallback) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  document.svgElement().appendChild(rect);

  xml::ApplySourceEditResult setResult = document.setElementAttribute(rect, "fill", "green");
  EXPECT_FALSE(setResult.applied);
  EXPECT_THAT(setResult.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("green")));

  xml::ApplySourceEditResult removeResult = document.removeElementAttribute(rect, "fill");
  EXPECT_FALSE(removeResult.applied);
  EXPECT_THAT(removeResult.diagnostic, Eq(std::nullopt));
  EXPECT_FALSE(rect.hasAttribute("fill"));
}

TEST(SVGDocument, SourceBackedDetachedElementAttributeHelpersUseDomFallback) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)");
  SVGRectElement detached = SVGRectElement::Create(document);

  xml::ApplySourceEditResult setResult = document.setElementAttribute(detached, "fill", "green");
  EXPECT_FALSE(setResult.applied);
  EXPECT_THAT(setResult.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(detached.getAttribute("fill"), Optional(Eq("green")));
  EXPECT_THAT(document.source(), testing::Not(testing::HasSubstr("green")));

  xml::ApplySourceEditResult removeResult = document.removeElementAttribute(detached, "fill");
  EXPECT_FALSE(removeResult.applied);
  EXPECT_THAT(removeResult.diagnostic, Eq(std::nullopt));
  EXPECT_FALSE(detached.hasAttribute("fill"));
}

TEST(SVGDocument, ProgrammaticInvalidAttributeSetReportsDiagnostic) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  document.svgElement().appendChild(rect);

  xml::ApplySourceEditResult result = document.setElementAttribute(rect, "width", "not-a-length");

  EXPECT_FALSE(result.applied);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("Invalid length or percentage"));
}

TEST(SVGDocument, SourceBackedSetElementTextContentUpdatesSourceAndProjection) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="label"/></svg>)");
  SVGElement text = document.querySelector("#label").value();

  xml::ApplySourceEditResult result = document.setElementTextContent(text, "hello & goodbye");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, xml::ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::HasSubstr("hello &amp; goodbye"));
  const auto& textComponent = text.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(textComponent.text, "hello & goodbye");
  EXPECT_THAT(textComponent.textChunks, testing::ElementsAre(RcString("hello & goodbye")));
}

TEST(SVGDocument, SourceBackedSetElementTextContentEmptyRemovesExistingTextNode) {
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="label">hello</text></svg>)");
  SVGElement text = document.querySelector("#label").value();

  xml::ApplySourceEditResult result = document.setElementTextContent(text, "");

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(<text id="label"></text>)"));
  const auto& textComponent = text.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(textComponent.text, "");
  EXPECT_THAT(textComponent.textChunks, testing::ElementsAre(RcString("")));
}

TEST(SVGDocument, SourceBackedSetElementTextContentReplacesChildElements) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="label">a<tspan>child</tspan>b</text></svg>)");
  SVGElement text = document.querySelector("#label").value();

  xml::ApplySourceEditResult result = document.setElementTextContent(text, "replacement");

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(result.scope, xml::ReparseScope::TextNode);
  EXPECT_THAT(result.sourceDeltas, testing::SizeIs(1));
  EXPECT_THAT(
      document.source(),
      Eq(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="label">replacement</text></svg>)"));
  EXPECT_EQ(text.entityHandle().get<components::TextComponent>().text, "replacement");
}

TEST(SVGDocument, SourceBackedSetElementTextContentRejectsElementWithoutXmlIdentity) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)");
  SVGRectElement detached = SVGRectElement::Create(document);

  xml::ApplySourceEditResult result = document.setElementTextContent(detached, "detached");

  EXPECT_FALSE(result.applied);
  EXPECT_EQ(result.scope, xml::ReparseScope::TextNode);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("without XML source identity"));
}

TEST(SVGDocument, SourceLessSetElementTextContentReturnsUnappliedResult) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  document.svgElement().appendChild(rect);

  xml::ApplySourceEditResult result = document.setElementTextContent(rect, "source-less");

  EXPECT_FALSE(result.applied);
  EXPECT_EQ(result.scope, xml::ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
}

TEST(SVGDocument, SetElementTextContentOnNonTextElementReportsDiagnostic) {
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><custom id="c">old</custom></svg>)");
  SVGElement custom = document.querySelector("#c").value();

  xml::ApplySourceEditResult result = document.setElementTextContent(custom, "new");

  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("not SVG text or style content"));
  EXPECT_THAT(document.source(), testing::HasSubstr(">new</custom>"));
}

TEST(SVGDocument, ReplaceElementTextSpansPreservesCDataAndReprojectsStyle) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><style id="s"><![CDATA[#old > rect { fill: red; }]]></style><rect id="new"/></svg>)");
  SVGElement style = document.querySelector("#s").value();
  // `<![CDATA[#old` -> "old" starts at byte 10 inside the `<style>` element's body.
  const std::vector<xml::XMLTextSpanEdit> edits = {
      xml::XMLTextSpanEdit{
          .childIndex = std::nullopt, .startOffset = 10, .endOffset = 13, .replacement = "new"},
  };

  xml::ApplySourceEditResult result = document.replaceElementTextSpans(style, edits);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, xml::ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(result.sourceDeltas, testing::SizeIs(1));
  EXPECT_THAT(document.source(), testing::HasSubstr("<![CDATA[#new > rect { fill: red; }]]>"));
  EXPECT_THAT(style.cast<SVGStyleElement>().textContent(),
              testing::StrEq("#new > rect { fill: red; }"));

  // A second consecutive CDATA edit updates the attached CDATA child in place and re-projects.
  const std::vector<xml::XMLTextSpanEdit> secondEdits = {
      xml::XMLTextSpanEdit{
          .childIndex = std::nullopt, .startOffset = 10, .endOffset = 13, .replacement = "two"},
  };
  xml::ApplySourceEditResult secondResult = document.replaceElementTextSpans(style, secondEdits);

  EXPECT_TRUE(secondResult.applied);
  EXPECT_EQ(secondResult.scope, xml::ReparseScope::TextNode);
  EXPECT_THAT(secondResult.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::HasSubstr("<![CDATA[#two > rect { fill: red; }]]>"));
  EXPECT_THAT(style.cast<SVGStyleElement>().textContent(),
              testing::StrEq("#two > rect { fill: red; }"));
}

TEST(SVGDocument, ReplaceElementTextSpansRejectsOverlappingSpansWithoutMutation) {
  const std::string_view kSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><style id="s">#old { fill: red; }</style></svg>)";
  auto document = ParseSVG(kSource);
  SVGElement style = document.querySelector("#s").value();
  const std::vector<xml::XMLTextSpanEdit> edits = {
      xml::XMLTextSpanEdit{
          .childIndex = std::nullopt, .startOffset = 1, .endOffset = 4, .replacement = "new"},
      xml::XMLTextSpanEdit{
          .childIndex = std::nullopt, .startOffset = 3, .endOffset = 5, .replacement = "x"},
  };

  xml::ApplySourceEditResult result = document.replaceElementTextSpans(style, edits);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.sourceDeltas, testing::IsEmpty());
  EXPECT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(document.source(), testing::StrEq(kSource));
}

TEST(SVGDocument, MixedContentTextNodeEditReprojectsTextChunks) {
  // Editing a text node inside an element with mixed content (text plus child elements) reprojects
  // the parent element's text, preserving chunk boundaries around the child element.
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <text id="m">one<tspan id="s">two</tspan>three</text>
    </svg>
  )");
  SVGElement text = document.querySelector("#m").value();
  const std::size_t valueOffset = document.source().find("one");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "ONE",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::HasSubstr(">ONE<tspan"));
  const auto& textComponent = text.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(textComponent.text, "ONEthree");
  EXPECT_THAT(textComponent.textChunks, testing::ElementsAre(RcString("ONE"), RcString("three")));
}

TEST(SVGDocument, TSpanTextEditInvalidatesAncestorTextRoot) {
  // Editing text inside a <tspan> marks the ancestor <text> root's text geometry dirty, walking
  // up the tree from the tspan (which is not itself a text root).
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="m"><tspan id="s">two</tspan></text></svg>)");
  SVGElement tspan = document.querySelector("#s").value();
  SVGElement text = document.querySelector("#m").value();
  text.entityHandle().remove<components::DirtyFlagsComponent>();
  const std::size_t valueOffset = document.source().find("two");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "TWO",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(tspan.entityHandle().get<components::TextComponent>().text, "TWO");

  const auto* dirtyFlags = text.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(dirtyFlags, nullptr);
  EXPECT_TRUE(dirtyFlags->test(components::DirtyFlagsComponent::TextGeometry));
}

TEST(SVGDocument, GlyphOrientationMutationInvalidatesAncestorTextGeometry) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="m"
    writing-mode="vertical-rl"><tspan id="s">A</tspan></text></svg>)");
  SVGElement tspan = document.querySelector("#s").value();
  SVGElement text = document.querySelector("#m").value();
  text.entityHandle().remove<components::DirtyFlagsComponent>();

  tspan.setAttribute("glyph-orientation-vertical", "0");

  const auto* dirtyFlags = text.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(dirtyFlags, nullptr);
  EXPECT_TRUE(dirtyFlags->test(components::DirtyFlagsComponent::TextGeometry));
}

TEST(SVGDocument, StandaloneAnchorTextEditProjectsWithoutTextRoot) {
  // An <a> outside of text content carries text components but has no <text> root ancestor; the
  // invalidation walk terminates at the document root without finding one.
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><a id="a1">hi</a></svg>)");
  SVGElement anchor = document.querySelector("#a1").value();
  const std::size_t valueOffset = document.source().find("hi");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 2)},
      .replacement = "bye",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(anchor.entityHandle().get<components::TextComponent>().text, "bye");
}

TEST(SVGDocument, CDataMixedContentEditReprojectsJoinedText) {
  // Editing CDATA contents adjacent to a plain text sibling reprojects the parent text element,
  // joining the text and CDATA into one chunk.
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="m">one<![CDATA[two]]></text></svg>)");
  SVGElement text = document.querySelector("#m").value();
  const std::size_t valueOffset = document.source().find("two");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "TWO",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::HasSubstr("<![CDATA[TWO]]>"));
  const auto& textComponent = text.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(textComponent.text, "oneTWO");
  EXPECT_THAT(textComponent.textChunks, testing::ElementsAre(RcString("oneTWO")));
}

TEST(SVGDocument, ProcessingInstructionValueEditAppliesWithoutProjectionDiagnostic) {
  // Editing processing instruction contents applies to the source without producing a projection
  // diagnostic, and does not disturb sibling elements.
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><?foo bar?><rect id="r"/></svg>)");
  const std::size_t valueOffset = document.source().find("bar");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "baz",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::HasSubstr("<?foo baz?>"));
  EXPECT_THAT(document.querySelector("#r"), Optional(ElementIdEq("r")));
}

TEST(SVGDocument, CommentValueEditAppliesWithoutProjectionDiagnostic) {
  // Editing comment contents applies to the source without producing a projection diagnostic,
  // and does not disturb sibling elements.
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><!-- note --><rect id="r"/></svg>)");
  const std::size_t valueOffset = document.source().find("note");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 4)},
      .replacement = "updated",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::HasSubstr("<!-- updated -->"));
  EXPECT_THAT(document.querySelector("#r"), Optional(ElementIdEq("r")));
}

TEST(SVGDocument, StyleTextEditWithElementChildReportsDiagnostic) {
  // Insert an element child into a <style> element, then edit the style text: reprojecting the
  // stylesheet encounters the unexpected element child.
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="s">rect { fill: red; }</style>
      <rect id="r"/>
    </svg>
  )");
  SVGElement style = document.querySelector("#s").value();
  SVGRectElement inserted = SVGRectElement::Create(document);
  inserted.setId("inserted");
  ASSERT_TRUE(document.insertElement(style, inserted).applied);

  const std::size_t valueOffset = document.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "blue",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("Unexpected <style> element contents"));
}

TEST(SVGDocument, SubtreeEditWithInvalidAttributeReportsProjectionDiagnostic) {
  // An edit spanning multiple children reparses the parent subtree; projecting the replacement
  // reports the invalid attribute on the new child.
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="host"><rect id="a" width="5"/><rect id="b"/></g></svg>)");
  const std::size_t editStart = document.source().find(R"(<rect id="a")");
  const std::string_view lastChild = R"(<rect id="b"/>)";
  const std::size_t lastChildOffset = document.source().find(lastChild);
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(lastChildOffset, std::string_view::npos);
  const std::size_t editEnd = lastChildOffset + lastChild.size();

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = R"(<rect id="c" width="not-a-length"/>)",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, xml::ReparseScope::ElementSubtree);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("Invalid length or percentage"));
  ASSERT_THAT(document.querySelector("#c"), Optional(ElementIdEq("c")));
  EXPECT_THAT(document.querySelector("#a"), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#b"), Eq(std::nullopt));
}

TEST(SVGDocument, SubtreeEditProjectsMixedTextChunks) {
  // Text content inserted through a source edit is projected by SVGDocument's subtree projection,
  // preserving chunk boundaries around child elements and concatenating adjacent text and CDATA.
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="host"><rect id="old"/></g></svg>)");
  const std::string_view oldChild = R"(<rect id="old"/>)";
  const std::size_t editStart = document.source().find(oldChild);
  ASSERT_NE(editStart, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + oldChild.size())},
      .replacement =
          R"(<text id="t2"><tspan>lead</tspan>mid<tspan>x</tspan>tail<![CDATA[cd]]></text><text id="t3">solo</text>)",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));

  SVGElement mixed = document.querySelector("#t2").value();
  const auto& mixedText = mixed.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(mixedText.text, "midtailcd");
  EXPECT_THAT(mixedText.textChunks,
              testing::ElementsAre(RcString(""), RcString("mid"), RcString("tailcd")));

  SVGElement solo = document.querySelector("#t3").value();
  const auto& soloText = solo.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(soloText.text, "solo");
  EXPECT_THAT(soloText.textChunks, testing::ElementsAre(RcString("solo")));
}

TEST(SVGDocument, RejectedTextProjectionPreservesLastValidText) {
  parser::SVGParser::Options options;
  options.maximumContentProjectionChunks = 3;
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="label">stable<tspan id="a"/><tspan id="b"/></text></svg>)",
      options);
  const std::size_t editStart = document.source().find("stable");
  const std::size_t lastChild = document.source().find(R"(<tspan id="b"/>)");
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(lastChild, std::string_view::npos);
  const std::size_t editEnd = lastChild + std::string_view(R"(<tspan id="b"/>)").size();

  std::string oversizedReplacement = "new";
  for (std::size_t i = 0; i <= options.maximumContentProjectionChunks; ++i) {
    oversizedReplacement += "<tspan/>";
  }

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = oversizedReplacement,
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, xml::ReparseScope::ElementSubtree);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("too many chunks"));
  SVGElement text = document.querySelector("#label").value();
  const auto& textComponent = text.entityHandle().get<components::TextComponent>();
  EXPECT_EQ(textComponent.text, "stable");
  EXPECT_THAT(textComponent.textChunks,
              testing::ElementsAre(RcString("stable"), RcString(""), RcString("")));
}

TEST(SVGDocument, IncrementalAttributePayloadReplacementEnforcesCapPlusOne) {
  parser::SVGParser::Options options;
  options.maximumParsedPayloadSize = 4608;
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" x="0"/></svg>)", options);

  const std::string acceptedValue(31, '1');
  const std::size_t attributeOffset = document.source().find(R"(x="0")");
  ASSERT_NE(attributeOffset, std::string_view::npos);
  std::size_t valueOffset = attributeOffset + 3;
  xml::ApplySourceEditResult accepted = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 1)},
      .replacement = acceptedValue,
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);
  ASSERT_THAT(accepted.diagnostic, Eq(std::nullopt));

  const auto* budget = document.registry().ctx().find<components::ParsedPayloadResourceBudget>();
  ASSERT_NE(budget, nullptr);
  EXPECT_EQ(budget->securityStats().attributeBytes, options.maximumParsedPayloadSize);

  valueOffset = document.source().find(acceptedValue);
  ASSERT_NE(valueOffset, std::string_view::npos);
  const std::string rejectedValue(32, '2');
  xml::ApplySourceEditResult rejected = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset),
                           FileOffset::Offset(valueOffset + acceptedValue.size())},
      .replacement = rejectedValue,
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(rejected.applied);
  ASSERT_TRUE(rejected.diagnostic.has_value());
  EXPECT_THAT(rejected.diagnostic->reason, testing::HasSubstr("parsed-payload budget"));
  EXPECT_EQ(budget->securityStats().attributeBytes, options.maximumParsedPayloadSize);
  EXPECT_TRUE(budget->securityStats().rejected);
}

TEST(SVGDocument, AttributePayloadCountsQualifiedNameBytesAtBoundary) {
  parser::SVGParser::Options options;
  options.maximumParsedPayloadSize = 4224;
  const auto makeSource = [](std::size_t nameBytes) {
    return std::string(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect )") +
           std::string(nameBytes, 'a') + R"(=""/></svg>)";
  };

  SVGDocument accepted = ParseSVG(makeSource(31), options);
  const auto* acceptedBudget =
      accepted.registry().ctx().find<components::ParsedPayloadResourceBudget>();
  ASSERT_NE(acceptedBudget, nullptr);
  EXPECT_FALSE(acceptedBudget->securityStats().rejected);
  EXPECT_EQ(acceptedBudget->securityStats().attributeBytes, options.maximumParsedPayloadSize);

  SVGDocument rejected = ParseSVG(makeSource(32), options);
  const auto* rejectedBudget =
      rejected.registry().ctx().find<components::ParsedPayloadResourceBudget>();
  ASSERT_NE(rejectedBudget, nullptr);
  EXPECT_TRUE(rejectedBudget->securityStats().rejected);
  EXPECT_EQ(rejectedBudget->securityStats().attributeBytes, 2112u);
}

TEST(SVGDocument, IncrementalTextPayloadReplacementReleasesAfterDetachedHandle) {
  parser::SVGParser::Options options;
  options.maximumParsedPayloadSize = 4608;
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="t"></text></svg>)", options);
  std::optional<SVGElement> text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());

  const std::string acceptedText(2112, ' ');
  xml::ApplySourceEditResult accepted = document.setElementTextContent(*text, acceptedText);
  ASSERT_TRUE(accepted.applied);
  ASSERT_THAT(accepted.diagnostic, Eq(std::nullopt));

  const auto* budget = document.registry().ctx().find<components::ParsedPayloadResourceBudget>();
  ASSERT_NE(budget, nullptr);
  EXPECT_EQ(budget->securityStats().retainedBytes, options.maximumParsedPayloadSize);

  const std::string rejectedText(2113, 'b');
  xml::ApplySourceEditResult rejected = document.setElementTextContent(*text, rejectedText);
  EXPECT_TRUE(rejected.applied);
  ASSERT_TRUE(rejected.diagnostic.has_value());
  EXPECT_THAT(rejected.diagnostic->reason, testing::HasSubstr("parsed-payload budget"));
  EXPECT_EQ(text->entityHandle().get<components::TextComponent>().text, acceptedText);
  EXPECT_TRUE(text->isEmptyForSelector(nullptr));
  EXPECT_EQ(budget->securityStats().retainedBytes, options.maximumParsedPayloadSize);

  xml::ApplySourceEditResult removed = document.removeElement(*text);
  ASSERT_TRUE(removed.applied);
  EXPECT_EQ(budget->securityStats().retainedBytes, options.maximumParsedPayloadSize);
  EXPECT_GT(budget->securityStats().projectedTextBytes, 0u);

  text.reset();
  EXPECT_LT(budget->securityStats().retainedBytes, options.maximumParsedPayloadSize);
  EXPECT_EQ(budget->securityStats().projectedTextBytes, 0u);
}

TEST(SVGDocument, IncrementalStylesheetPreflightsFamilyCapacityBeforeReplacingProjection) {
  components::DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.parsedPayloadBytes = 5800;
  familyLimits.maximumTotalRetainedBytes = 5800;
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>(familyLimits);
  SVGDocument::Settings settings;
  settings.resourceFamilyBudget = family;
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><style id="s">a{x:0}</style></svg>)", warnings,
      parser::SVGParser::Options(), std::move(settings));
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed).result();

  const std::string_view initialCss = "a{x:0}";
  std::size_t cssOffset = document.source().find(initialCss);
  ASSERT_NE(cssOffset, std::string_view::npos);
  const std::string acceptedCss = "a{x:1}";
  xml::ApplySourceEditResult accepted = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(cssOffset),
                           FileOffset::Offset(cssOffset + initialCss.size())},
      .replacement = acceptedCss,
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);
  ASSERT_THAT(accepted.diagnostic, Eq(std::nullopt));
  const std::size_t retainedBeforeRejection = family->totalRetainedBytes();
  const auto* payloadBudget =
      document.registry().ctx().find<components::ParsedPayloadResourceBudget>();
  ASSERT_NE(payloadBudget, nullptr);
  const SVGElement styleElement = *document.querySelector("#s");
  const Entity styleEntity = styleElement.unsafeEntityHandle().entity();
  EXPECT_FALSE(styleElement.entityHandle().all_of<components::TextComponent>());
  EXPECT_TRUE(styleElement.entityHandle().get<components::StylesheetComponent>().isCssType());
  const auto rejectedPreflight =
      components::ParsedPayloadResourceBudget::estimateStylesheetPreflightBytes(7, 7 + 64);
  ASSERT_TRUE(rejectedPreflight.has_value());
  EXPECT_EQ(*rejectedPreflight, 7u * 512u + 7u + 64u);
  EXPECT_FALSE(
      payloadBudget->canReserve(styleEntity, *rejectedPreflight,
                                components::ParsedPayloadResourceBudget::Category::Stylesheet));

  cssOffset = document.source().find(acceptedCss);
  ASSERT_NE(cssOffset, std::string_view::npos);
  const std::string rejectedCss = "a{x:00}";
  xml::ApplySourceEditResult rejected = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(cssOffset),
                           FileOffset::Offset(cssOffset + acceptedCss.size())},
      .replacement = rejectedCss,
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(rejected.applied);
  ASSERT_THAT(rejected.mutations, testing::Not(testing::IsEmpty()));
  EXPECT_EQ(rejected.mutations.front().kind, xml::XMLMutation::Kind::NodeValueChanged);
  EXPECT_TRUE(payloadBudget->securityStats().rejected);
  const auto styleNode = xml::XMLNode::TryCast(styleElement.entityHandle());
  ASSERT_TRUE(styleNode.has_value());
  EXPECT_THAT(styleNode->value(), Optional(Eq(rejectedCss)));
  ASSERT_TRUE(rejected.diagnostic.has_value());
  EXPECT_THAT(rejected.diagnostic->reason, testing::HasSubstr("parsed-payload budget"));
  const auto& stylesheet =
      document.querySelector("#s")->entityHandle().get<components::StylesheetComponent>();
  EXPECT_EQ(stylesheet.text, acceptedCss);
  EXPECT_EQ(family->totalRetainedBytes(), retainedBeforeRejection);
}

TEST(SVGDocument, IncrementalSourceEditsEnforceCumulativeTreeNodeLimitTransactionally) {
  parser::SVGParser::Options options;
  options.maximumTreeNodes = 4;
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="host"><rect id="a"/></g></svg>)", options);

  const std::string_view firstChild = R"(<rect id="a"/>)";
  std::size_t editStart = document.source().find(firstChild);
  ASSERT_NE(editStart, std::string_view::npos);
  xml::ApplySourceEditResult accepted = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + firstChild.size())},
      .replacement = R"(<rect id="a"/><circle id="b"/>)",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);
  ASSERT_THAT(accepted.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(document.elementCount(), 4u);

  const std::string_view currentChildren = R"(<rect id="a"/><circle id="b"/>)";
  editStart = document.source().find(currentChildren);
  ASSERT_NE(editStart, std::string_view::npos);
  const std::string sourceBefore = std::string(document.source());
  const std::uint64_t versionBefore = document.sourceVersion();
  xml::ApplySourceEditResult rejected = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + currentChildren.size())},
      .replacement = R"(<rect id="a"/><circle id="b"/><ellipse id="c"/>)",
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  EXPECT_EQ(rejected.scope, xml::ReparseScope::ElementSubtree);
  ASSERT_TRUE(rejected.diagnostic.has_value());
  EXPECT_THAT(rejected.diagnostic->reason, testing::HasSubstr("tree-node limit"));
  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_EQ(document.sourceVersion(), versionBefore);
  EXPECT_THAT(document.querySelector("#c"), Eq(std::nullopt));
  EXPECT_EQ(document.elementCount(), 4u);
}

TEST(SVGDocument, IncrementalSourceEditAllowsIdentityPreservingMoveAtNodeLimit) {
  parser::SVGParser::Options options;
  options.maximumTreeNodes = 4;
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="host"><rect id="a"/><circle id="b"/></g></svg>)",
      options);
  const SVGElement originalA = *document.querySelector("#a");
  const SVGElement originalB = *document.querySelector("#b");

  const std::string_view children = R"(<rect id="a"/><circle id="b"/>)";
  const std::size_t editStart = document.source().find(children);
  ASSERT_NE(editStart, std::string_view::npos);
  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + children.size())},
      .replacement = R"(<circle id="b"/><rect id="a"/>)",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(*document.querySelector("#a"), originalA);
  EXPECT_EQ(*document.querySelector("#b"), originalB);
  SVGElement host = *document.querySelector("#host");
  ASSERT_TRUE(host.firstChild().has_value());
  EXPECT_EQ(host.firstChild()->id(), "b");
  ASSERT_TRUE(host.firstChild()->nextSibling().has_value());
  EXPECT_EQ(host.firstChild()->nextSibling()->id(), "a");
}

TEST(SVGDocument, IncrementalSourceEditsEnforceResultingGlobalTreeDepthTransactionally) {
  parser::SVGParser::Options options;
  options.maximumTreeNodes = 10;
  options.maximumTreeDepth = 4;
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="host"><rect id="a"/></g></svg>)", options);

  const std::string_view initialChild = R"(<rect id="a"/>)";
  std::size_t editStart = document.source().find(initialChild);
  ASSERT_NE(editStart, std::string_view::npos);
  xml::ApplySourceEditResult accepted = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + initialChild.size())},
      .replacement = R"(<g id="nested"><rect id="a"/></g>)",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);
  ASSERT_THAT(accepted.diagnostic, Eq(std::nullopt));

  const std::string_view nestedChild = R"(<rect id="a"/>)";
  editStart = document.source().find(nestedChild);
  ASSERT_NE(editStart, std::string_view::npos);
  const std::string sourceBefore = std::string(document.source());
  const std::uint64_t versionBefore = document.sourceVersion();
  xml::ApplySourceEditResult rejected = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + nestedChild.size())},
      .replacement = R"(<g id="too-deep"><rect id="a"/></g>)",
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  EXPECT_EQ(rejected.scope, xml::ReparseScope::ElementSubtree);
  ASSERT_TRUE(rejected.diagnostic.has_value());
  EXPECT_THAT(rejected.diagnostic->reason, testing::HasSubstr("tree-depth limit"));
  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_EQ(document.sourceVersion(), versionBefore);
  EXPECT_THAT(document.querySelector("#too-deep"), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#nested"), Optional(ElementIdEq("nested")));
}

TEST(SVGDocument, SourceBackedInsertAndRemoveElementUpdateSource) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="group"></g></svg>)");
  SVGElement group = document.querySelector("#group").value();
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setId("inserted");

  xml::ApplySourceEditResult insertResult = document.insertElement(group, rect);
  EXPECT_TRUE(insertResult.applied);
  EXPECT_THAT(document.querySelector("#inserted"), Optional(ElementIdEq("inserted")));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(<rect id="inserted"/>)"));

  xml::ApplySourceEditResult removeResult = document.removeElement(rect);
  EXPECT_TRUE(removeResult.applied);
  EXPECT_THAT(document.querySelector("#inserted"), Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::Not(testing::HasSubstr("inserted")));
}

TEST(SVGDocument, SourceBackedInsertBeforeXmlReferenceUpdatesSourceOrder) {
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="a"/><rect id="b"/></svg>)");
  SVGElement reference = document.querySelector("#b").value();
  SVGRectElement inserted = SVGRectElement::Create(document);
  inserted.setId("inserted");

  xml::ApplySourceEditResult result =
      document.insertElement(document.svgElement(), inserted, reference);

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  const std::string_view source = document.source();
  const std::size_t aOffset = source.find(R"(id="a")");
  const std::size_t insertedOffset = source.find(R"(id="inserted")");
  const std::size_t bOffset = source.find(R"(id="b")");
  ASSERT_NE(aOffset, std::string_view::npos);
  ASSERT_NE(insertedOffset, std::string_view::npos);
  ASSERT_NE(bOffset, std::string_view::npos);
  EXPECT_LT(aOffset, insertedOffset);
  EXPECT_LT(insertedOffset, bOffset);
}

TEST(SVGDocument, SourceBackedMoveElementBetweenParentsMarksOldParentRemoved) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="a"><rect id="moved"/></g>
    <g id="b"></g>
  </svg>)");
  SVGElement sourceParent = document.querySelector("#a").value();
  SVGElement targetParent = document.querySelector("#b").value();
  SVGElement moved = document.querySelector("#moved").value();

  xml::ApplySourceEditResult result = document.insertElement(targetParent, moved);

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(sourceParent.firstChild(), Eq(std::nullopt));
  ASSERT_THAT(targetParent.firstChild(), Optional(ElementIdEq("moved")));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(<g id="a"></g>)"));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(<g id="b"><rect id="moved"/></g>)"));
}

/// Matches an \ref xml::ApplySourceEditResult whose operation was fully applied.
MATCHER(WasApplied, "") {
  *result_listener << (arg.applied ? "which was applied" : "which was not applied");
  if (arg.diagnostic.has_value()) {
    *result_listener << ", diagnostic " << *arg.diagnostic;
  }
  return arg.applied;
}

/// An element move whose moved children have no public handle.
struct MoveWithoutHandlesCase {
  std::string_view name;
  std::string_view moved;  //!< Source of the moved element, whose id is "moved".
};

void PrintTo(const MoveWithoutHandlesCase& value, std::ostream* os) {
  *os << value.name;
}

class SVGDocumentMoveWithoutHandlesTest : public testing::TestWithParam<MoveWithoutHandlesCase> {
protected:
  void SetUp() override { ASSERT_THAT(typeBefore_, Optional(testing::_)); }

  /// Type of the moved element's first child element.
  std::optional<ElementType> childType() {
    const std::optional<SVGElement> child = document_.querySelector("#moved > *");
    return child ? std::optional<ElementType>(child->type()) : std::nullopt;
  }

  /// Entity number of the element with the id "child", without a handle that would keep it alive.
  std::optional<std::uint32_t> entityWithId() {
    const std::optional<SVGElement> child = document_.querySelector("#child");
    return child ? std::optional<std::uint32_t>(entt::to_integral(child->entityHandle().entity()))
                 : std::nullopt;
  }

  /// Expect the moved element at \p selector with the content it had before the move.
  void expectMovedTo(std::string_view selector) {
    EXPECT_THAT(QueriedId(document_.querySelector(selector)), Optional(Eq("moved")));
    EXPECT_THAT(document_.source(), testing::HasSubstr(GetParam().moved));
    EXPECT_THAT(childType(), Eq(typeBefore_));
    EXPECT_THAT(entityWithId(), Eq(entityBefore_)) << "a child with an id must stay the same node";
    EXPECT_THAT(document_.handle()->detachedNodeState().detachedRoots, testing::IsEmpty())
        << "replaced nodes must be collected once the insertion ends";
  }

  SVGDocument document_ = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="target"/>)" +
                                   std::string(GetParam().moved) + "</svg>");
  std::optional<ElementType> typeBefore_ = childType();
  std::optional<std::uint32_t> entityBefore_ = entityWithId();
};

TEST_P(SVGDocumentMoveWithoutHandlesTest, InsertElement) {
  const xml::ApplySourceEditResult result = document_.insertElement(
      *document_.querySelector("#target"), *document_.querySelector("#moved"));

  EXPECT_THAT(result, WasApplied());
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  expectMovedTo("#target > #moved");
}

TEST_P(SVGDocumentMoveWithoutHandlesTest, AppendChild) {
  document_.querySelector("#target")->appendChild(*document_.querySelector("#moved"));

  expectMovedTo("#target > #moved");
}

TEST_P(SVGDocumentMoveWithoutHandlesTest, InsertBefore) {
  document_.svgElement().insertBefore(*document_.querySelector("#moved"),
                                      document_.querySelector("#target"));

  expectMovedTo("svg > #moved:first-child");
}

TEST_P(SVGDocumentMoveWithoutHandlesTest, ReplaceChild) {
  document_.svgElement().replaceChild(*document_.querySelector("#moved"),
                                      *document_.querySelector("#target"));

  EXPECT_THAT(QueriedId(document_.querySelector("#target")), Eq(std::nullopt));
  expectMovedTo("svg > #moved");
}

INSTANTIATE_TEST_SUITE_P(
    SVGDocument, SVGDocumentMoveWithoutHandlesTest,
    testing::Values(MoveWithoutHandlesCase{"NoText", R"(<g id="moved"><rect/></g>)"},
                    MoveWithoutHandlesCase{"Indented", "<g id=\"moved\">\n    <rect/>\n  </g>"},
                    MoveWithoutHandlesCase{"IndentedWithId",
                                           "<g id=\"moved\">\n    <rect id=\"child\"/>\n  </g>"},
                    MoveWithoutHandlesCase{
                        "IndentedNested",
                        "<g id=\"moved\">\n    <g id=\"child\">\n      <rect/>\n    </g>\n  </g>"},
                    MoveWithoutHandlesCase{"TextBeforeElement", R"(<g id="moved">c<rect/></g>)"},
                    MoveWithoutHandlesCase{"TextInsideChildWithId",
                                           R"(<svg id="moved"><text id="child">ab</text></svg>)"},
                    MoveWithoutHandlesCase{"TextWithSpan",
                                           R"(<text id="moved">c<tspan>d</tspan></text>)"}),
    [](const auto& info) { return std::string(info.param.name); });

TEST(SVGDocument, InsertElementLeavesCollectionToAnOuterDeferral) {
  SVGDocument document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="target"/><g id="moved"> <rect/> <circle id="kept"/> </g></svg>)");
  {
    DetachedNodeCollectionDeferral outer = document.handle()->deferDetachedNodeCollection();
    document.removeElement(*document.querySelector("#moved > rect"));
    EXPECT_THAT(document.insertElement(*document.querySelector("#target"),
                                       *document.querySelector("#moved")),
                WasApplied());
    EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, testing::SizeIs(1));
  }

  components::NodeLifetimeCollector::Collect(document.registry());
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(<circle id="kept"/>)"));
  EXPECT_THAT(QueriedId(document.querySelector("#target > #moved > circle")), Optional(Eq("kept")));
  EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, testing::IsEmpty());
}

TEST(SVGDocument, RefusedInsertElementLeavesNoDetachedNodes) {
  SVGDocument document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="moved"> <g id="inner"/> </g></svg>)");

  const xml::ApplySourceEditResult result =
      document.insertElement(*document.querySelector("#inner"), *document.querySelector("#moved"));

  EXPECT_THAT(result, testing::Not(WasApplied()));
  EXPECT_THAT(result.diagnostic,
              Optional(testing::Field("reason", &ParseDiagnostic::reason,
                                      Eq("Cannot move a node into its descendant"))));
  EXPECT_THAT(QueriedId(document.querySelector("svg > #moved > #inner")), Optional(Eq("inner")));
  EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, testing::IsEmpty());
}

constexpr std::string_view kRenderedShadowSource = R"(
<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
     width="100" height="100">
  <defs><g id="shape"><rect width="10" height="10"/></g></defs>
  <use id="host" xlink:href="#shape"/>
  <g id="ordinary"><rect id="old"/></g>
  <g id="destination"></g>
</svg>)";

void InstantiateRenderedShadowTree(SVGDocument& document) {
  document.setCanvasSize(100, 100);
  Renderer renderer;
  renderer.draw(document);
  ASSERT_FALSE(renderer.takeSnapshot().empty());
}

TEST(SVGDocument, SourceBackedInsertIgnoresRenderedShadowNodes) {
  SVGDocument document = ParseSVG(kRenderedShadowSource);
  InstantiateRenderedShadowTree(document);
  SVGRectElement inserted = SVGRectElement::Create(document);
  inserted.setId("inserted");

  xml::ApplySourceEditResult result =
      document.insertElement(*document.querySelector("#destination"), inserted);

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#inserted"), Optional(ElementIdEq("inserted")));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(<rect id="inserted"/>)"));
}

TEST(SVGDocument, SourceBackedSubtreeEditIgnoresRenderedShadowNodes) {
  SVGDocument document = ParseSVG(kRenderedShadowSource);
  InstantiateRenderedShadowTree(document);
  const std::size_t oldOffset = document.source().find(R"(<rect id="old"/>)");
  ASSERT_NE(oldOffset, std::string_view::npos);

  xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(oldOffset), FileOffset::Offset(oldOffset + 16)},
      .replacement = R"(<circle id="edited"/>)",
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#old"), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#edited"), Optional(ElementIdEq("edited")));
}

TEST(SVGDocument, SourceBackedMoveOfRenderedShadowHostIgnoresComputedChildren) {
  SVGDocument document = ParseSVG(kRenderedShadowSource);
  InstantiateRenderedShadowTree(document);
  SVGElement host = *document.querySelector("#host");
  SVGElement destination = *document.querySelector("#destination");

  xml::ApplySourceEditResult result = document.insertElement(destination, host);

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(destination.firstChild(), Optional(ElementIdEq("host")));
  const std::string_view source = document.source();
  EXPECT_LT(source.find(R"(id="destination")"), source.find(R"(id="host")"));
}

namespace {

/// Tag names of \p node's XML children walked with firstChild()/nextSibling(). `std::optional<
/// xml::XMLNode>` has no printer, so listing names is what names a leaked entity on failure.
std::vector<std::string> ForwardXmlChildTagNames(const xml::XMLNode& node) {
  std::vector<std::string> names;
  for (std::optional<xml::XMLNode> child = node.firstChild(); child.has_value();
       child = child->nextSibling()) {
    names.emplace_back(child->tagName().name);
  }
  return names;
}

/// Tag names of \p node's XML children walked with lastChild()/previousSibling(), reverse order.
std::vector<std::string> ReverseXmlChildTagNames(const xml::XMLNode& node) {
  std::vector<std::string> names;
  for (std::optional<xml::XMLNode> child = node.lastChild(); child.has_value();
       child = child->previousSibling()) {
    names.emplace_back(child->tagName().name);
  }
  return names;
}

}  // namespace

TEST(SVGDocument, RenderedShadowContentIsNotVisibleThroughTheXmlTree) {
  SVGDocument document = ParseSVG(kRenderedShadowSource);
  InstantiateRenderedShadowTree(document);
  SVGElement host = *document.querySelector("#host");
  std::optional<xml::XMLNode> hostNode = xml::XMLNode::TryCast(host.entityHandle());
  ASSERT_THAT(hostNode, testing::Ne(std::nullopt));

  // Rendering instantiated the referenced `<g>` as entities parented under `<use>`. They are not
  // XML nodes, so the authored document still sees `<use>` as childless.
  EXPECT_THAT(ForwardXmlChildTagNames(*hostNode), testing::IsEmpty());
  EXPECT_THAT(ReverseXmlChildTagNames(*hostNode), testing::IsEmpty());
  EXPECT_THAT(std::string(std::string_view(hostNode->serializeToString(0, /*prettyPrint=*/false))),
              testing::AllOf(testing::StartsWith("<use "), testing::EndsWith("/>")));
}

TEST(SVGDocument, ValueLocationOfUseIgnoresRenderedShadowNodes) {
  for (const std::string_view content : {"text", "  "}) {
    SCOPED_TRACE(testing::Message() << "content \"" << content << "\"");
    const std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg">)"
                               R"(<defs><rect id="shape" width="10" height="10"/></defs>)"
                               R"(<use id="host" href="#shape">)" +
                               std::string(content) + "</use></svg>";
    SVGDocument document = ParseSVG(source);
    InstantiateRenderedShadowTree(document);
    const SVGElement host = document.querySelector("#host").value();
    const xml::XMLNode hostNode = xml::XMLNode::TryCast(host.entityHandle()).value();

    const std::optional<SourceRange> range = hostNode.getValueLocation();

    ASSERT_THAT(range, Optional(testing::_));
    const std::size_t end = source.find("</use>");
    EXPECT_THAT(range->start.offset, Optional(end - content.size()));
    EXPECT_THAT(range->end.offset, Optional(end));
  }
}

TEST(SVGDocument, SourceBackedInsertInvalidElementReportsProjectionDiagnostic) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="group"></g></svg>)");
  SVGElement group = document.querySelector("#group").value();
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setId("bad");
  rect.setAttribute("width", "not-a-length");

  xml::ApplySourceEditResult result = document.insertElement(group, rect);

  EXPECT_TRUE(result.applied);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("Invalid length or percentage"));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(width="not-a-length")"));
}

TEST(SVGDocument, SourceBackedInsertBeforeProgrammaticReferenceReportsDiagnostic) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"></svg>)");
  SVGRectElement reference = SVGRectElement::Create(document);
  reference.setId("reference");

  SVGRectElement inserted = SVGRectElement::Create(document);
  inserted.setId("inserted");

  xml::ApplySourceEditResult result =
      document.insertElement(document.svgElement(), inserted, reference);

  EXPECT_FALSE(result.applied);
  EXPECT_EQ(result.scope, xml::ReparseScope::ElementSubtree);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("without XML source identity"));
  EXPECT_THAT(document.querySelector("#inserted"), Eq(std::nullopt));
}

TEST(SVGDocument, ProgrammaticInsertElementFallbackDoesNotMutateSourceLessDocument) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setId("detached");

  xml::ApplySourceEditResult result = document.insertElement(document.svgElement(), rect);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#detached"), Eq(std::nullopt));
}

TEST(SVGDocument, SourceBackedInsertElementWithoutXmlParentIdentityFallsBackToUnapplied) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)");
  SVGRectElement detachedParent = SVGRectElement::Create(document);
  SVGRectElement child = SVGRectElement::Create(document);
  child.setId("child");

  xml::ApplySourceEditResult result = document.insertElement(detachedParent, child);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#child"), Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::Not(testing::HasSubstr("child")));
}

TEST(SVGDocument, SourceBackedRemoveProgrammaticElementWithXmlIdentityUpdatesSource) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)");
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setId("programmatic");
  document.svgElement().appendChild(rect);
  ASSERT_THAT(document.querySelector("#programmatic"), Optional(ElementIdEq("programmatic")));

  xml::ApplySourceEditResult result = document.removeElement(rect);

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#programmatic"), Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::Not(testing::HasSubstr("programmatic")));
}

TEST(SVGDocument, ProgrammaticRemoveElementFallbackRemovesAttachedElement) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setId("attached");
  document.svgElement().appendChild(rect);
  ASSERT_THAT(document.querySelector("#attached"), Optional(ElementIdEq("attached")));

  xml::ApplySourceEditResult result = document.removeElement(rect);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#attached"), Eq(std::nullopt));
}

TEST(SVGDocument, SourceBackedRemoveDetachedElementWithoutXmlIdentityIsUnapplied) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)");
  SVGRectElement detached = SVGRectElement::Create(document);
  detached.setId("detached");

  xml::ApplySourceEditResult result = document.removeElement(detached);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#detached"), Eq(std::nullopt));
  EXPECT_THAT(document.source(), testing::Not(testing::HasSubstr("detached")));
}

TEST(SVGDocument, SourceBackedRemoveRootElementIsRefused) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="10" height="20"><rect id="child"/></svg>)");
  const std::string sourceBefore(document.source());

  xml::ApplySourceEditResult result = document.removeElement(document.svgElement());

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic,
              Optional(testing::Field("reason", &ParseDiagnostic::reason,
                                      testing::HasSubstr("document root element"))));
  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_THAT(document.querySelector("#child"), Optional(ElementIdEq("child")));
  // Sizing the document reads the root's sized-element properties.
  EXPECT_THAT(document.canvasSize(), Vector2Eq(10, 20));
}

TEST(SVGDocument, SourceBackedRemoveOfRootThroughElementIsRefused) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="10" height="20"><rect id="child"/></svg>)");
  const std::string sourceBefore(document.source());

  document.svgElement().remove();

  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_THAT(document.querySelector("#child"), Optional(ElementIdEq("child")));
  EXPECT_THAT(document.canvasSize(), Vector2Eq(10, 20));
}

TEST(SVGDocument, ProgrammaticRemoveRootElementIsRefused) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setId("child");
  document.svgElement().appendChild(rect);
  const Vector2i sizeBefore = document.canvasSize();

  xml::ApplySourceEditResult result = document.removeElement(document.svgElement());
  document.svgElement().remove();

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic,
              Optional(testing::Field("reason", &ParseDiagnostic::reason,
                                      testing::HasSubstr("document root element"))));
  EXPECT_THAT(document.querySelector("#child"), Optional(ElementIdEq("child")));
  EXPECT_THAT(document.canvasSize(), Vector2Eq(sizeBefore.x, sizeBefore.y));
}

TEST(SVGDocument, TypedMutationHelperWrapsDomOperations) {
  SVGDocument document;
  SVGRectElement kept = SVGRectElement::Create(document);
  SVGRectElement inserted = SVGRectElement::Create(document);
  SVGRectElement replacement = SVGRectElement::Create(document);

  document.withWriteAccess([&](SVGDocumentMutation& mutation) {
    EXPECT_EQ(&mutation.access().registry(), &document.registry());
    mutation.setCanvasSize(64, 32);
    mutation.useAutomaticCanvasSize();
    mutation.appendChild(document.svgElement(), kept);
    mutation.setAttribute(kept, "id", "kept");
    mutation.removeAttribute(kept, "id");
    mutation.insertBefore(document.svgElement(), inserted, kept);
    mutation.replaceChild(document.svgElement(), replacement, inserted);
    mutation.removeChild(document.svgElement(), replacement);
    mutation.remove(kept);
  });

  EXPECT_EQ(document.canvasSize(), Vector2i(512, 512));
  EXPECT_EQ(document.svgElement().firstChild(), std::nullopt);
}

/**
 * Verify that the document's root element is an `<svg>` element.
 */
TEST(SVGDocument, RootElementTag) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 300 300">
      <circle id="c1" cx="150" cy="150" r="50"/>
    </svg>
  )");

  EXPECT_EQ(document.svgElement().type(), ElementType::SVG);
}

TEST(SVGDocument, ProjectsKnownElementTypes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <a id="anchor"><tspan id="anchor-tspan">link</tspan></a>
      <circle id="circle"/>
      <clipPath id="clip"><rect id="clip-rect"/></clipPath>
      <defs id="defs"/>
      <ellipse id="ellipse"/>
      <filter id="filter"><feGaussianBlur id="blur"/></filter>
      <g id="group"/>
      <line id="line"/>
      <path id="path"/>
      <polygon id="polygon"/>
      <polyline id="polyline"/>
      <rect id="rect"/>
      <style id="style">rect { fill: red; }</style>
      <switch id="switch"/>
      <text id="text"><tspan id="tspan">hello</tspan></text>
      <custom id="custom"/>
    </svg>
  )");

  EXPECT_EQ(document.querySelector("#anchor")->type(), ElementType::A);
  EXPECT_EQ(document.querySelector("#circle")->type(), ElementType::Circle);
  EXPECT_EQ(document.querySelector("#clip")->type(), ElementType::ClipPath);
  EXPECT_EQ(document.querySelector("#defs")->type(), ElementType::Defs);
  EXPECT_EQ(document.querySelector("#ellipse")->type(), ElementType::Ellipse);
  EXPECT_EQ(document.querySelector("#filter")->type(), ElementType::Filter);
  EXPECT_EQ(document.querySelector("#blur")->type(), ElementType::FeGaussianBlur);
  EXPECT_EQ(document.querySelector("#group")->type(), ElementType::G);
  EXPECT_EQ(document.querySelector("#line")->type(), ElementType::Line);
  EXPECT_EQ(document.querySelector("#path")->type(), ElementType::Path);
  EXPECT_EQ(document.querySelector("#polygon")->type(), ElementType::Polygon);
  EXPECT_EQ(document.querySelector("#polyline")->type(), ElementType::Polyline);
  EXPECT_EQ(document.querySelector("#rect")->type(), ElementType::Rect);
  EXPECT_EQ(document.querySelector("#style")->type(), ElementType::Style);
  EXPECT_EQ(document.querySelector("#switch")->type(), ElementType::Switch);
  EXPECT_EQ(document.querySelector("#text")->type(), ElementType::Text);
  EXPECT_EQ(document.querySelector("#tspan")->type(), ElementType::TSpan);
  EXPECT_EQ(document.querySelector("#custom")->type(), ElementType::Unknown);

  EXPECT_TRUE(
      document.querySelector("#anchor")->entityHandle().all_of<components::TextComponent>());
  EXPECT_TRUE(
      document.querySelector("#text")->entityHandle().all_of<components::TextRootComponent>());
  EXPECT_TRUE(
      document.querySelector("#style")->entityHandle().all_of<components::StylesheetComponent>());
}

/**
 * Verify that the width() and height() accessors reflect the canvas size.
 */
TEST(SVGDocument, WidthHeightAccessors) {
  SVGDocument doc;
  doc.setCanvasSize(123, 456);
  EXPECT_EQ(doc.width(), 123);
  EXPECT_EQ(doc.height(), 456);
}

/**
 * Verify that when the viewBox and canvas size are identical,
 * the `canvasFromDocumentTransform()` is the identity transform.
 */
TEST(SVGDocument, CanvasFromDocumentTransformIdentity) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
    </svg>
  )");

  const Transform2d transform = document.canvasFromDocumentTransform();
  EXPECT_TRUE(transform.isIdentity()) << "transform=" << transform;
}

/**
 * Verify that when the canvas size differs from the viewBox, \c canvasFromDocumentTransform()
 * returns a transformation in `destinationFromSource` notation that maps coordinates from the
 * document's viewBox (source) to the canvas-scaled output space (destination).
 *
 * For a viewBox of 200×200 and a canvas size of 100×200, the transformation scales the x-coordinate
 * by 0.5 (i.e. a point (50, 100) in the viewBox is mapped to (25, 100) in canvas space),
 * while the y-coordinate remains unchanged.
 */
TEST(SVGDocument, CanvasFromDocumentTransformScaling) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="100" height="200">
    </svg>
  )");

  const Transform2d transform = document.canvasFromDocumentTransform();
  EXPECT_EQ(transform.transformPosition(Vector2d(50, 100)), Vector2d(25, 100));
}

/**
 * Verify that the equality operator distinguishes between different documents.
 *
 * Documents referencing the same underlying registry (via copy construction) compare equal,
 * while independently created documents are not equal.
 */
TEST(SVGDocument, EqualityOperator) {
  SVGDocument doc1;
  SVGDocument doc2 =
      doc1.svgElement().ownerDocument();  // Should refer to the same underlying registry.
  EXPECT_TRUE(doc1 == doc2);

  SVGDocument doc3;
  EXPECT_FALSE(doc1 == doc3);
}

/**
 * Verify that more advanced query selectors work correctly.
 *
 * This includes using attribute selectors and descendant combinators.
 */
TEST(SVGDocument, QuerySelectorAdvanced) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
       <g id="group1">
           <rect id="r1" x="10" y="10" width="50" height="50" data-type="foo"/>
       </g>
       <g id="group2">
           <rect id="r2" x="70" y="10" width="50" height="50" data-type="bar"/>
       </g>
    </svg>
  )");
  // Query by attribute.
  EXPECT_THAT(document.querySelector("[data-type='bar']"), Optional(ElementIdEq("r2")));
  // Query using descendant combinator and id selectors.
  EXPECT_THAT(document.querySelector("svg > g#group1 > rect"), Optional(ElementIdEq("r1")));
}

TEST(SVGDocument, RetiringAnUnmappedDuplicateIdKeepsTheMappedElement) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><rect id='same'/><circle id='same'/></svg>");
  auto first = document.querySelector("rect");
  auto duplicate = document.querySelector("circle");
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(duplicate.has_value());
  auto& context = document.registry().ctx().get<components::SVGDocumentContext>();
  EXPECT_EQ(context.getEntityById(RcString("same")), first->entityHandle().entity());
  duplicate->setId("other");
  EXPECT_EQ(context.getEntityById(RcString("same")), first->entityHandle().entity());
  first->setId("moved");
  EXPECT_EQ(context.getEntityById(RcString("same")), Entity(entt::null));
  EXPECT_EQ(context.getEntityById(RcString("moved")), first->entityHandle().entity());
}

TEST(SVGDocument, AttachedReplacementIdSurvivesRetainedDetachedNodeCollection) {
  SVGDocument document;
  auto root = document.svgElement();
  std::optional<SVGRectElement> original = SVGRectElement::Create(document);
  root.appendChild(*original);
  original->setId("same");
  const Entity originalEntity = original->entityHandle().entity();
  root.removeChild(*original);
  ASSERT_TRUE(document.registry().valid(originalEntity));

  auto replacement = SVGRectElement::Create(document);
  root.appendChild(replacement);
  replacement.setId("same");
  auto& context = document.registry().ctx().get<components::SVGDocumentContext>();
  EXPECT_EQ(context.getEntityById(RcString("same")), replacement.entityHandle().entity());
  original.reset();
  EXPECT_FALSE(document.registry().valid(originalEntity));
  EXPECT_EQ(context.getEntityById(RcString("same")), replacement.entityHandle().entity());
}

TEST(SVGDocument, DetachedDuplicateIdCannotDisplaceAttachedMapping) {
  SVGDocument document;
  auto attached = SVGRectElement::Create(document);
  document.svgElement().appendChild(attached);
  attached.setId("same");
  {
    auto detached = SVGRectElement::Create(document);
    detached.setId("same");
    auto& context = document.registry().ctx().get<components::SVGDocumentContext>();
    EXPECT_EQ(context.getEntityById(RcString("same")), attached.entityHandle().entity());
  }
  auto& context = document.registry().ctx().get<components::SVGDocumentContext>();
  EXPECT_EQ(context.getEntityById(RcString("same")), attached.entityHandle().entity());
}

TEST(SVGDocument, AnimationReferenceBudgetIsSharedAndSticky) {
  auto document =
      ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><g><g><rect id='r'/></g></g></svg>");
  components::AnimationResourceBudget budget;
  ASSERT_EQ(
      budget.reserveReferenceWork(components::AnimationResourceBudget::kMaximumReferenceWork - 32),
      true);
  EXPECT_EQ(components::FindAnimationReference(document.registry(), "missing", budget),
            Entity(entt::null));
  EXPECT_EQ(budget.rejected(), false);
  EXPECT_LT(budget.remainingReferenceWork(), 32u);
  EXPECT_EQ(components::FindAnimationReference(document.registry(), "missing", budget),
            Entity(entt::null));
  EXPECT_EQ(budget.rejected(), true);
  EXPECT_EQ(components::FindAnimationReference(document.registry(), "r", budget),
            Entity(entt::null));
}

TEST(SVGDocument, AnimationReferenceBudgetRejectsLongIdBeforeLookup) {
  SVGDocument document;
  components::AnimationResourceBudget budget;
  const std::string id(components::AnimationResourceBudget::kMaximumReferenceWork + 1, 'x');
  EXPECT_EQ(components::FindAnimationReference(document.registry(), id, budget),
            Entity(entt::null));
  EXPECT_EQ(budget.rejected(), true);
  EXPECT_EQ(budget.remainingReferenceWork(),
            components::AnimationResourceBudget::kMaximumReferenceWork);
}

/// Number of animations in the documents of these tests.
constexpr int kAnimationCount = 100;

/// An id of 511 bytes, so that all ids have the same length.
/// @param prefix Seven characters.
/// @param index Number that makes the id unique, below 1000.
std::string LongId(std::string_view prefix, int index) {
  return std::string(prefix) + std::to_string(1000 + index) + std::string(500, 'x');
}

TEST(SVGDocument, AnimationReferenceExhaustionDoesNotPublishPartialEvents) {
  std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg'><rect id='button'>"
      "<set id='first' attributeName='width' to='12' begin='button.click' dur='2s'/>";
  for (int i = 0; i < kAnimationCount; ++i) {
    source += "<set id='" + LongId("present", i) + "' attributeName='width' to='8' begin='" +
              LongId("missing", i) + ".click' dur='2s'/>";
  }
  source += "</rect></svg>";
  auto document = ParseSVG(source);
  const auto target = document.querySelector("#button");
  const auto first = document.querySelector("#first");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  EXPECT_EQ(document.dispatchAnimationEvent("click", *target), false);
  const auto& state = first->entityHandle().get<components::AnimationStateComponent>();
  EXPECT_THAT(state.eventBeginTimes, testing::IsEmpty());
  EXPECT_THAT(state.eventEndTimes, testing::IsEmpty());
}

TEST(SVGDocument, AnimationFullHistoryDoesNotPartiallyAcceptAnotherTarget) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><rect id='button'>"
      "<set id='first' attributeName='width' to='12' begin='button.click' dur='1s'/>"
      "<set id='full' attributeName='width' to='8' begin='button.click' dur='1s'/></rect></svg>");
  const auto target = document.querySelector("#button");
  const auto first = document.querySelector("#first");
  const auto full = document.querySelector("#full");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_THAT(full, testing::Ne(std::nullopt));
  auto& fullState = full->entityHandle().get_or_emplace<components::AnimationStateComponent>();
  for (int i = 0; i < 1024; ++i) {
    fullState.eventBeginTimes.push_back(i);
  }
  document.setTime(2048);
  EXPECT_EQ(document.dispatchAnimationEvent("click", *target), false);
  EXPECT_THAT(first->entityHandle().get<components::AnimationStateComponent>().eventBeginTimes,
              testing::IsEmpty());
  EXPECT_THAT(fullState.eventBeginTimes, testing::SizeIs(1024));
  EXPECT_EQ(fullState.eventBeginTimes.back(), 1023);
}

TEST(SVGDocument, AnimationHistoryAllocationExhaustionDoesNotPublishEvents) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><rect id='button'>";
  for (int i = 0; i < 600; ++i) {
    source += "<set attributeName='width' to='8' begin='button.click' dur='1s'/>";
  }
  source += "</rect></svg>";
  auto document = ParseSVG(source);
  const auto target = document.querySelector("#button");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  EXPECT_EQ(document.dispatchAnimationEvent("click", *target), false);
  for (const auto& [entity, state] :
       document.registry().view<components::AnimationStateComponent>().each()) {
    SCOPED_TRACE(static_cast<unsigned>(entity));
    EXPECT_THAT(state.eventBeginTimes, testing::IsEmpty());
    EXPECT_THAT(state.eventEndTimes, testing::IsEmpty());
  }
}

TEST(SVGDocument, AnimationTimingSourceIdsNamesSyncbaseEventAndRepeatSources) {
  EXPECT_THAT(AnimationTimingSourceIds("a.end; 2s; b.click + 1s; c.repeat(2)"),
              testing::ElementsAre("a", "b", "c"));
  EXPECT_THAT(AnimationTimingSourceIds("0s; indefinite"), testing::IsEmpty());
  EXPECT_THAT(AnimationTimingSourceIds("click"), testing::IsEmpty())
      << "an event on the animation's own target names no id";
  EXPECT_THAT(AnimationTimingSourceIds("a.end +"), testing::IsEmpty()) << "an invalid list";
}

TEST(SVGDocument, AnimationTimingSourceReferencesRetainDecodedIdRanges) {
  constexpr std::string_view value = " a.end; 2s; r.one.click + 1s; escaped&name.repeat(2); click";
  const std::size_t a = value.find("a.end");
  const std::size_t dotted = value.find("r.one.click");
  const std::size_t escaped = value.find("escaped&name.repeat");

  EXPECT_THAT(AnimationTimingSourceReferences(value),
              testing::ElementsAre(TimingReferenceIs("a", a, a + 1),
                                   TimingReferenceIs("r.one", dotted, dotted + 5),
                                   TimingReferenceIs("escaped&name", escaped, escaped + 12)));
}

TEST(SVGDocument, AnimationTimingSourceReferencesOmitValuesWithoutParsedSources) {
  EXPECT_THAT(AnimationTimingSourceReferences("0s; indefinite; click; source.end +"),
              testing::IsEmpty());
}

TEST(SVGDocument, AnimationTimingSourceReferencesRejectOverBudgetListsAsAWhole) {
  std::string list = "source.click";
  for (std::size_t i = 0; i < 1024; ++i) {
    list += ";0s";
  }
  EXPECT_THAT(AnimationTimingSourceReferences(list), testing::IsEmpty());
}

TEST(SVGDocument, AnimationTargetQueryUsesAttachedIdentityAndNamespace) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><rect id='r'/><circle id='r'/>"
      "<set href='#r' attributeName='opacity' to='0.5'/>"
      "<g id='foreign'><set xmlns='urn:foreign' attributeName='opacity' to='0.5'/></g></svg>");
  auto first = document.querySelector("rect");
  auto duplicate = document.querySelector("circle");
  auto foreign = document.querySelector("#foreign");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_THAT(duplicate, testing::Ne(std::nullopt));
  ASSERT_THAT(foreign, testing::Ne(std::nullopt));
  EXPECT_EQ(IsAnimationTarget(*first), true);
  EXPECT_EQ(IsAnimationTarget(*duplicate), false);
  EXPECT_EQ(IsAnimationTarget(*foreign), false);
  ASSERT_EQ(document.removeElement(*first).applied, true);
  EXPECT_EQ(IsAnimationTarget(*first), false);
  EXPECT_EQ(IsAnimationTarget(*duplicate), true);
}

TEST(SVGDocument, AnimatedAttributeValuesReportsParsedValueLists) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><rect id='r'>"
      "<animate id='keyframes' attributeName='fill' from='red' to='url(#g)' by='blue' "
      "values='url(#a) ; green;url(#b)' dur='1s'/>"
      "<animate id='fromTo' attributeName='stroke' from='red' to='blue' dur='1s'/>"
      "<set id='set' attributeName='fill' to='url(#g)'/>"
      "<set id='emptySet' attributeName='fill'/>"
      "</rect></svg>");
  const auto element = [&document](const char* selector) {
    const auto found = document.querySelector(selector);
    EXPECT_THAT(found, testing::Ne(std::nullopt)) << selector;
    return *found;
  };

  EXPECT_THAT(AnimatedAttributeValues(element("#keyframes")),
              testing::Optional(SVGAnimatedAttributeValues{
                  .attributeName = "fill",
                  .values = {"red", "url(#g)", "blue", "url(#a)", "green", "url(#b)"}}));
  EXPECT_THAT(AnimatedAttributeValues(element("#fromTo")),
              testing::Optional(SVGAnimatedAttributeValues{.attributeName = "stroke",
                                                           .values = {"red", "blue"}}));
  EXPECT_THAT(AnimatedAttributeValues(element("#set")),
              testing::Optional(
                  SVGAnimatedAttributeValues{.attributeName = "fill", .values = {"url(#g)"}}));
  EXPECT_THAT(AnimatedAttributeValues(element("#emptySet")),
              testing::Optional(SVGAnimatedAttributeValues{.attributeName = "fill", .values = {}}));
  EXPECT_EQ(AnimatedAttributeValues(element("#r")), std::nullopt);
}

TEST(SVGDocument, AnimationTargetQueryObservesHrefEditsBeforeSampling) {
  const std::pair<const char*, const char*> declarations[] = {
      {"set", "attributeName='opacity' to='0.5'"},
      {"animate", "attributeName='opacity' to='0.5' dur='1s'"},
      {"animateTransform", "attributeName='transform' type='translate' to='10' dur='1s'"},
      {"animateMotion", "path='M0 0H10' dur='1s'"},
  };
  for (const auto& [tag, attributes] : declarations) {
    SCOPED_TRACE(tag);
    auto document = ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink'>"
        "<rect id='a'/><circle id='b'/><g id='parent'><" +
        std::string(tag) + " id='animation' href='#a' " + attributes + "/></g></svg>");
    auto animation = document.querySelector("#animation");
    const auto first = document.querySelector("#a");
    const auto second = document.querySelector("#b");
    const auto parent = document.querySelector("#parent");
    ASSERT_TRUE(animation && first && second && parent);
    EXPECT_TRUE(IsAnimationTarget(*first));
    animation->setAttribute("href", "#b");
    EXPECT_FALSE(IsAnimationTarget(*first));
    EXPECT_TRUE(IsAnimationTarget(*second));
    animation->setAttribute(xml::XMLQualifiedNameRef("xlink", "href"), "#a");
    animation->setAttribute("href", "");
    EXPECT_FALSE(IsAnimationTarget(*first));
    EXPECT_FALSE(IsAnimationTarget(*second));
    EXPECT_FALSE(IsAnimationTarget(*parent));
    animation->removeAttribute("href");
    EXPECT_TRUE(IsAnimationTarget(*first));
    animation->removeAttribute(xml::XMLQualifiedNameRef("xlink", "href"));
    const std::string source(document.source());
    EXPECT_FALSE(IsAnimationTarget(*first));
    EXPECT_FALSE(IsAnimationTarget(*second));
    EXPECT_TRUE(IsAnimationTarget(*parent));
    EXPECT_EQ(document.source(), source);
  }
}

TEST(SVGDocument, AnimationTargetQueryConservativelyProtectsOnReferenceExhaustion) {
  std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg'><rect id='target'/><rect id='unnamed'/>";
  for (int i = 0; i < kAnimationCount; ++i) {
    source += "<set id='" + LongId("present", i) + "' href='#" + LongId("missing", i) +
              "' attributeName='width' to='8'/>";
  }
  source += "<set href='#target' attributeName='width' to='12'/></svg>";
  auto document = ParseSVG(source);
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  EXPECT_EQ(IsAnimationTarget(*target), true);
  // No animation names this one.
  const auto unnamed = document.querySelector("#unnamed");
  ASSERT_THAT(unnamed, testing::Ne(std::nullopt));
  EXPECT_EQ(IsAnimationTarget(*unnamed), true);
}

TEST(SVGDocument, AnimationTargetQueryConservativelyProtectsOnDeclarationOverflow) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><rect id='target'/>";
  for (int i = 0; i < 4097; ++i) {
    source += "<set attributeName='opacity' to='1'/>";
  }
  source += "</svg>";
  auto document = ParseSVG(source);
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  EXPECT_EQ(IsAnimationTarget(*target), true);
}

TEST(SVGDocument, AnimationControlsAndLifecyclePreserveSourceAndClock) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><rect>
      <animate id="a" attributeName="width" from="0" to="100" begin="indefinite" dur="1s" repeatCount="3"/>
    </rect></svg>)svg";
  parser::SVGParser::Options options;
  options.enableExperimental = true;
  auto document = ParseSVG(source, options);
  auto animation = document.querySelector("#a");
  ASSERT_THAT(animation, testing::Ne(std::nullopt));
  document.setTime(1);
  EXPECT_EQ(document.beginAnimation(*animation), true);
  auto batch = document.animationEvents(0, 5);
  EXPECT_EQ(batch.complete, true);
  ASSERT_THAT(batch.events, testing::SizeIs(4));
  EXPECT_THAT(
      batch.events,
      testing::ElementsAre(
          testing::AllOf(testing::Field(&SVGAnimationEvent::type, SVGAnimationEvent::Type::Begin),
                         testing::Field(&SVGAnimationEvent::time, 1)),
          testing::AllOf(testing::Field(&SVGAnimationEvent::type, SVGAnimationEvent::Type::Repeat),
                         testing::Field(&SVGAnimationEvent::time, 2)),
          testing::AllOf(testing::Field(&SVGAnimationEvent::repeatIndex, 2),
                         testing::Field(&SVGAnimationEvent::time, 3)),
          testing::AllOf(testing::Field(&SVGAnimationEvent::type, SVGAnimationEvent::Type::End),
                         testing::Field(&SVGAnimationEvent::time, 4))));
  document.setTime(2.5);
  EXPECT_EQ(document.endAnimation(*animation), true);
  batch = document.animationEvents(2, 5);
  ASSERT_THAT(batch.events, testing::SizeIs(1));
  EXPECT_EQ(batch.events.front().time, 2.5);
  EXPECT_EQ(document.currentTime(), 2.5);
  EXPECT_EQ(document.source(), source);
}

TEST(SVGDocument, AnimationControlsRejectForeignDetachedAndSecureTargets) {
  parser::SVGParser::Options options;
  options.enableExperimental = true;
  constexpr std::string_view source = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="r"><set id="a" attributeName="fill" to="red" begin="focus"/></rect></svg>)svg";
  auto first = ParseSVG(source, options);
  auto second = ParseSVG(source, options);
  auto local = first.querySelector("#a");
  auto foreign = second.querySelector("#a");
  ASSERT_THAT(local, testing::Ne(std::nullopt));
  ASSERT_THAT(foreign, testing::Ne(std::nullopt));
  EXPECT_EQ(first.beginAnimation(*foreign), false);
  local->remove();
  EXPECT_EQ(first.beginAnimation(*local), false);
  ParseWarningSink warnings;
  SVGDocument::Settings settings;
  settings.processingMode = ProcessingMode::SecureAnimated;
  auto secure = parser::SVGParser::ParseSVG(source, warnings, options, std::move(settings));
  ASSERT_THAT(secure, NoParseError());
  auto animation = secure.result().querySelector("#a");
  ASSERT_THAT(animation, testing::Ne(std::nullopt));
  EXPECT_EQ(secure.result().beginAnimation(*animation), false);
  EXPECT_EQ(secure.result().dispatchAnimationEvent("focus", *animation), false);
}

TEST(SVGDocument, AnimationLifecycleQueryFailsClosedOnExcessiveEvents) {
  parser::SVGParser::Options options;
  options.enableExperimental = true;
  auto document = ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect>
    <set attributeName="fill" to="red" dur="0.001s" repeatCount="indefinite"/>
    </rect></svg>)svg",
                           options);
  const auto batch = document.animationEvents(-1, 100);
  EXPECT_EQ(batch.complete, false);
  EXPECT_THAT(batch.events, testing::IsEmpty());
}

TEST(SVGDocument, AnimationLifecycleQueryRejectsNonprogressingRepeatTimes) {
  auto document = ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect>
    <animate attributeName="width" from="0" to="100" begin="1s" dur="1e-300s" repeatCount="indefinite"/>
    </rect></svg>)svg");
  const auto batch = document.animationEvents(1, 2);
  EXPECT_EQ(batch.complete, false);
  EXPECT_THAT(batch.events, testing::IsEmpty());
}

TEST(SVGDocument, SourceInsertedForeignAnimationStaysUnknown) {
  auto document =
      ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><g id="group"/></svg>)svg");
  const std::string source(document.source());
  const auto start = source.find("<g");
  const auto end = source.find("/>", start) + 2;
  const auto result = document.applySourceEdit(xml::XMLEditIntent{
      .range = {FileOffset::Offset(start), FileOffset::Offset(end)},
      .replacement =
          R"svg(<g xmlns:x="urn:foreign"><x:animate id="foreign" attributeName="width" from="0" to="100" dur="1s"/></g>)svg",
      .sourceVersion = document.sourceVersion(),
  });
  EXPECT_EQ(result.applied, true);
  const auto foreign = document.querySelector("#foreign");
  ASSERT_THAT(foreign, testing::Ne(std::nullopt));
  EXPECT_EQ(foreign->type(), ElementType::Unknown);
  EXPECT_THAT(document.animationEvents(-1, 2).events, testing::IsEmpty());
}

TEST(SVGDocument, AnimationNamespaceRoundtripDiscardsOldEventSessionOnlyOnUpdate) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><rect id='button'>"
      "<set id='animation' attributeName='width' to='12' begin='button.click' dur='2s' "
      "restart='never'/></rect></svg>");
  const auto target = document.querySelector("#button");
  auto animation = document.querySelector("#animation");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  ASSERT_THAT(animation, testing::Ne(std::nullopt));
  EXPECT_EQ(document.dispatchAnimationEvent("click", *target), true);
  animation->setAttribute("xmlns", "urn:foreign");
  EXPECT_EQ(IsAnimationTarget(*target), false);
  EXPECT_THAT(animation->entityHandle().get<components::AnimationStateComponent>().eventBeginTimes,
              testing::ElementsAre(0.0));
  EXPECT_THAT(document.animationEvents(-1, 3).events, testing::IsEmpty());
  EXPECT_EQ(animation->entityHandle().try_get<components::AnimationStateComponent>(), nullptr);
  animation->removeAttribute("xmlns");
  EXPECT_THAT(document.animationEvents(-1, 3).events, testing::IsEmpty());
  document.setTime(4);
  EXPECT_EQ(document.dispatchAnimationEvent("click", *target), true);
  EXPECT_THAT(animation->entityHandle().get<components::AnimationStateComponent>().eventBeginTimes,
              testing::ElementsAre(4.0));
}

TEST(SVGDocument, AnimationControlsRejectRetainedForeignNamespaceHandle) {
  auto document = ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect>
    <animate id="a" attributeName="width" from="0" to="100" dur="1s" begin="indefinite"/>
    </rect></svg>)svg");
  auto animation = document.querySelector("#a").value();
  animation.setAttribute("xmlns", "urn:foreign");
  EXPECT_EQ(document.beginAnimation(animation), false);
  EXPECT_EQ(document.endAnimation(animation), false);
  animation.removeAttribute("xmlns");
  EXPECT_EQ(document.beginAnimation(animation), true);
}

namespace {

std::string MakeTwoFrameGifDataUri(uint16_t delayCs, uint16_t loopCount) {
  GifEncoder encoder({.width = 2, .height = 2, .loopCount = loopCount});
  const std::vector<uint8_t> red = {255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255};
  const std::vector<uint8_t> green = {0, 255, 0, 255, 0, 255, 0, 255,
                                      0, 255, 0, 255, 0, 255, 0, 255};
  EXPECT_TRUE(encoder.addFrame(red, 0, delayCs));
  EXPECT_TRUE(encoder.addFrame(green, 0, delayCs));
  return "data:image/gif;base64," + EncodeBase64Data(encoder.finish());
}

std::optional<double> NextAnimationFrameTime(SVGDocument& document) {
  return document.withWriteAccess([](DocumentWriteAccess& access) {
    return components::AnimationSystem().nextAnimationFrameTime(access.registry());
  });
}

}  // namespace

TEST(SVGDocument, AnimationSystemNextFrameTimeSkipsDiscreteHoldsAcrossSeeks) {
  auto doc = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect>
    <animate attributeName="fill" values="red;blue;green" keyTimes="0;.25;.75"
             dur="4s" repeatCount="2" calcMode="discrete"/></rect></svg>)");
  for (auto [time, next] : {std::pair{0.0, 1.0}, {1.0, 3.0}, {3.5, 4.0}, {6.0, 7.0}, {0.5, 1.0}}) {
    doc.setTime(time);
    EXPECT_THAT(NextAnimationFrameTime(doc), testing::Optional(testing::DoubleEq(next)));
  }
  doc.setTime(8.0);
  EXPECT_EQ(NextAnimationFrameTime(doc), std::nullopt);
}

TEST(SVGDocument, AnimationSystemNextFrameTimeCoversStaticSmilGifAndSecureStatic) {
  {
    auto staticDoc = ParseSVG(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect width="10" height="10"/></svg>)svg");
    EXPECT_THAT(NextAnimationFrameTime(staticDoc), testing::Eq(std::nullopt));
  }

  {
    auto setDoc =
        ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect width="10" height="10">
      <set attributeName="fill" to="green" begin="0.5s" dur="1s"/>
    </rect></svg>)svg");
    EXPECT_THAT(NextAnimationFrameTime(setDoc), testing::Optional(testing::DoubleEq(0.5)));
    setDoc.setTime(0.5);
    EXPECT_THAT(NextAnimationFrameTime(setDoc), testing::Optional(testing::DoubleEq(1.5)));
    setDoc.setTime(1.5);
    EXPECT_THAT(NextAnimationFrameTime(setDoc), testing::Eq(std::nullopt));
  }

  {
    auto animateDoc =
        ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect width="10" height="10">
      <animate attributeName="opacity" from="1" to="0" begin="0.25s" dur="1s"/>
    </rect></svg>)svg");
    EXPECT_THAT(NextAnimationFrameTime(animateDoc), testing::Optional(testing::DoubleEq(0.25)));
    animateDoc.setTime(0.5);
    EXPECT_THAT(NextAnimationFrameTime(animateDoc), testing::Optional(testing::DoubleEq(0.5)));
    animateDoc.setTime(1.25);
    EXPECT_THAT(NextAnimationFrameTime(animateDoc), testing::Eq(std::nullopt));
  }

  // Combined <set> and finite-loop animated GIF (N=1 -> 2 plays: 0..0.1, 0.1..0.2, 0.2..0.3, hold).
  {
    const std::string gifUri = MakeTwoFrameGifDataUri(/*delayCs=*/10, /*loopCount=*/1);
    auto combined = ParseSVG(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"10\" height=\"10\">"
        "<rect width=\"10\" height=\"10\"><set attributeName=\"fill\" to=\"blue\" begin=\"0.25s\" "
        "dur=\"1s\"/></rect>"
        "<image width=\"2\" height=\"2\" href=\"" +
        gifUri + "\"/></svg>");
    EXPECT_THAT(NextAnimationFrameTime(combined), testing::Optional(testing::DoubleEq(0.1)));
    combined.setTime(0.2);
    EXPECT_THAT(NextAnimationFrameTime(combined), testing::Optional(testing::DoubleEq(0.25)));
    combined.setTime(0.25);
    EXPECT_THAT(NextAnimationFrameTime(combined), testing::Optional(testing::DoubleEq(0.3)));
    combined.setTime(0.3);
    EXPECT_THAT(NextAnimationFrameTime(combined), testing::Optional(testing::DoubleEq(1.25)));
    combined.setTime(1.25);
    EXPECT_THAT(NextAnimationFrameTime(combined), testing::Eq(std::nullopt));
  }

  // SecureStatic documents never report animation boundaries.
  {
    const std::string gifUri = MakeTwoFrameGifDataUri(/*delayCs=*/10, /*loopCount=*/0);
    const std::string svg =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"10\" height=\"10\">"
        "<image width=\"2\" height=\"2\" href=\"" +
        gifUri + "\"/></svg>";
    ParseWarningSink warnings;
    SVGDocument::Settings settings;
    settings.processingMode = ProcessingMode::SecureStatic;
    auto parsed = parser::SVGParser::ParseSVG(svg, warnings, {}, std::move(settings));
    ASSERT_FALSE(parsed.hasError());
    EXPECT_THAT(NextAnimationFrameTime(parsed.result()), testing::Eq(std::nullopt));
  }

  // Active dur="indefinite" does not interpolate, so it sleeps until end (remove) or stays idle
  // (freeze) rather than returning currentTime.
  {
    auto removeDoc =
        ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect width="10" height="10">
      <animate attributeName="opacity" from="1" to="0" begin="0s" dur="indefinite" end="2s"
               fill="remove"/>
    </rect></svg>)svg");
    EXPECT_THAT(NextAnimationFrameTime(removeDoc), testing::Optional(testing::DoubleEq(2.0)));

    auto freezeDoc =
        ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect width="10" height="10">
      <animate attributeName="opacity" from="1" to="0" begin="0s" dur="indefinite" end="2s"
               fill="freeze"/>
    </rect></svg>)svg");
    EXPECT_THAT(NextAnimationFrameTime(freezeDoc), testing::Eq(std::nullopt));
  }

  // Inline SVG <image> sub-documents are static, so the query does not load them.
  {
    auto svgImageDoc = ParseSVG(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="10" height="10">
      <image width="10" height="10"
             href="data:image/svg+xml;utf8,%3Csvg%20xmlns='http://www.w3.org/2000/svg'%20width='4'%20height='4'%3E%3Crect%20width='4'%20height='4'%20fill='green'/%3E%3C/svg%3E"/>
    </svg>)svg");
    svgImageDoc.setThreadingMode(ThreadingMode::ConcurrentDom);
    EXPECT_THAT(NextAnimationFrameTime(svgImageDoc), testing::Eq(std::nullopt));
  }
}

TEST(SVGDocument, SharedGifTimelineSynchronizesMultipleImages) {
  const std::string gifUri = MakeTwoFrameGifDataUri(/*delayCs=*/10, /*loopCount=*/1);
  auto doc = ParseSVG(
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"10\" height=\"10\">"
      "<image id=\"a\" x=\"0\" y=\"0\" width=\"2\" height=\"2\" href=\"" +
      gifUri +
      "\"/>"
      "<image id=\"b\" x=\"4\" y=\"0\" width=\"2\" height=\"2\" href=\"" +
      gifUri + "\"/></svg>");
  EXPECT_THAT(NextAnimationFrameTime(doc), testing::Optional(testing::DoubleEq(0.1)));
  doc.setTime(0.1);
  EXPECT_THAT(NextAnimationFrameTime(doc), testing::Optional(testing::DoubleEq(0.2)));
  doc.setTime(0.3);
  EXPECT_THAT(NextAnimationFrameTime(doc), testing::Eq(std::nullopt));
  doc.restartAnimations();
  EXPECT_DOUBLE_EQ(doc.currentTime(), 0.0);
  EXPECT_THAT(NextAnimationFrameTime(doc), testing::Optional(testing::DoubleEq(0.1)));
}

TEST(SVGDocument, HitTestOnNeverDrawnDocumentLeavesPendingRenderInvalidationFalse) {
  auto document = ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
        <rect id="shape" x="4" y="4" width="16" height="16" fill="red"/>
      </svg>)svg");
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());

  DonnerController controller(document);
  EXPECT_THAT(controller.findIntersecting(Vector2d(10, 10)), Optional(ElementIdEq("shape")));
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());
}

TEST(SVGDocument, HitTestPreservesPendingRenderInvalidationUntilDraw) {
  auto document = ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
        <rect id="shape" x="4" y="4" width="16" height="16" fill="red"/>
      </svg>)svg");
  Renderer renderer;
  renderer.draw(document);
  ASSERT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());

  auto shape = document.querySelector("#shape");
  ASSERT_THAT(shape, Optional(ElementIdEq("shape")));

  DonnerController controller(document);
  auto verifyEditPreservedAcrossHitTests = [&](const char* label, const Vector2d& point,
                                               std::string_view expectedId) {
    SCOPED_TRACE(label);
    ASSERT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());
    EXPECT_THAT(controller.findIntersecting(point), Optional(ElementIdEq(expectedId)));
    EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());
    EXPECT_THAT(document.preflightFontResourcesForElement(*shape).status,
                Eq(FontResourcePreflight::Status::NeedsRender));
    EXPECT_THAT(controller.findAllIntersecting(point), testing::Not(testing::IsEmpty()));
    EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());
    EXPECT_THAT(controller.cursorAt(point), Optional(testing::_));
    EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());
    const auto snapshot = controller.captureHitTest();
    ASSERT_THAT(snapshot, testing::NotNull());
    EXPECT_THAT(snapshot->findIntersecting(point), Optional(ElementIdEq(expectedId)));
    EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());

    const auto& state = document.registry().ctx().get<components::RenderTreeState>();
    const uint64_t fullBefore = state.counters.fullRebuilds;
    const uint64_t retainedBefore = state.counters.retainedUpdates;
    const uint64_t instancesBefore = state.counters.instanceRebuilds;
    for (int i = 0; i < 3; ++i) {
      EXPECT_THAT(controller.findIntersecting(point), Optional(ElementIdEq(expectedId)));
      EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());
    }
    EXPECT_THAT(state.counters.fullRebuilds, Eq(fullBefore));
    EXPECT_THAT(state.counters.retainedUpdates, Eq(retainedBefore));
    EXPECT_THAT(state.counters.instanceRebuilds, Eq(instancesBefore));

    renderer.draw(document);
    EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());
    EXPECT_THAT(document.preflightFontResourcesForElement(*shape).status,
                testing::Ne(FontResourcePreflight::Status::NeedsRender));
  };

  shape->setAttribute("fill", "blue");
  verifyEditPreservedAcrossHitTests("fill-edit", Vector2d(10, 10), "shape");

  shape->setAttribute("x", "8");
  verifyEditPreservedAcrossHitTests("geometry-edit", Vector2d(14, 10), "shape");

  SVGRectElement added = SVGRectElement::Create(document);
  added.setId("added");
  added.setX(Lengthd(2));
  added.setY(Lengthd(2));
  added.setWidth(Lengthd(6));
  added.setHeight(Lengthd(6));
  added.setStyle("fill: green");
  document.svgElement().appendChild(added);
  verifyEditPreservedAcrossHitTests("structural-edit", Vector2d(4, 4), "added");
}

TEST(SVGDocument, DirectEnsureComputedComponentsRebuildsInstancesOnNextDraw) {
  auto document = ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
        <rect id="shape" x="0" y="0" width="16" height="16" fill="red"/>
      </svg>)svg");

  {
    ParseWarningSink warnings;
    components::RenderingContext context(document.registry());
    context.ensureComputedComponents(warnings);
  }
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());

  Renderer renderer;
  renderer.draw(document);
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());
  EXPECT_THAT(document.registry().view<components::RenderingInstanceComponent>().empty(),
              testing::IsFalse());

  SVGRectElement added = SVGRectElement::Create(document);
  added.setId("overlay");
  added.setX(Lengthd(0));
  added.setY(Lengthd(0));
  added.setWidth(Lengthd(16));
  added.setHeight(Lengthd(16));
  added.setStyle("fill: blue");
  document.svgElement().appendChild(added);
  ASSERT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());

  {
    ParseWarningSink warnings;
    components::RenderingContext context(document.registry());
    context.ensureComputedComponents(warnings);
  }
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());
  EXPECT_THAT(document.registry().view<components::RenderingInstanceComponent>().empty(),
              testing::IsTrue());

  renderer.draw(document);
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());
  EXPECT_THAT(document.registry().view<components::RenderingInstanceComponent>().empty(),
              testing::IsFalse());
}

TEST(SVGDocument, SettledTransformReplacedWithCssVariableInvalidatesHitTestAndDraw) {
  auto document = ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="32" style="--shift: translate(24px, 0px)">
        <rect id="shape" x="4" y="4" width="12" height="12" transform="translate(8, 0)" fill="red"/>
      </svg>)svg");
  Renderer renderer;
  renderer.draw(document);
  ASSERT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());

  auto shape = document.querySelector("#shape");
  ASSERT_THAT(shape, Optional(ElementIdEq("shape")));

  DonnerController controller(document);
  EXPECT_THAT(controller.findIntersecting(Vector2d(16, 10)), Optional(ElementIdEq("shape")));
  EXPECT_THAT(controller.findIntersecting(Vector2d(32, 10)), Eq(std::nullopt));

  shape->setAttribute("transform", "var(--shift)");
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());
  EXPECT_THAT(controller.findIntersecting(Vector2d(16, 10)), Eq(std::nullopt));
  EXPECT_THAT(controller.findIntersecting(Vector2d(32, 10)), Optional(ElementIdEq("shape")));
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsTrue());

  renderer.draw(document);
  EXPECT_THAT(document.hasPendingRenderInvalidation(), testing::IsFalse());
}

TEST(SVGDocument, RemoveElementsBatchesSourceFiltersForeignConcurrentDomAndSupportsProgrammatic) {
  auto document = ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><g id="grp"><rect id="nested" width="4" height="4"/></g><rect id="r1" width="4" height="4"/><rect id="keep" width="4" height="4"/></svg>)svg");

  // Foreign element from a ConcurrentDom document must be filtered before touching its handle.
  SVGDocument foreignDoc;
  foreignDoc.setThreadingMode(ThreadingMode::ConcurrentDom);
  SVGElement foreignRect = [&]() {
    auto writeAccess = foreignDoc.writeAccess();
    SVGRectElement rect = SVGRectElement::Create(foreignDoc);
    foreignDoc.svgElement().appendChild(rect);
    return SVGElement(rect);
  }();

  const SVGElement grp = document.querySelector("#grp").value();
  const SVGElement nested = document.querySelector("#nested").value();
  const SVGElement r1 = document.querySelector("#r1").value();
  const SVGElement root = document.svgElement();
  const auto store = document.xmlDocument().sharedSourceStore();
  ASSERT_NE(store, nullptr);

  document.registry().clear<components::DirtyFlagsComponent>();
  const std::uint64_t versionBefore = document.sourceVersion();
  const std::size_t anchorsBefore = store->resourceStats().liveAnchorCount;

  const std::vector<SVGElement> batch = {foreignRect, root, r1, nested, grp, r1};
  const xml::ApplySourceEditResult result = document.removeElements(batch);

  ASSERT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(document.sourceVersion(), versionBefore + 1);
  EXPECT_EQ(store->resourceStats().lastAnchorUpdateWork, anchorsBefore);
  EXPECT_EQ(result.sourceDeltas.size(), 2u);
  EXPECT_EQ(
      document.source(),
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect id="keep" width="4" height="4"/></svg>)svg");
  EXPECT_THAT(document.querySelector("#grp"), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#nested"), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#r1"), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#keep"), Optional(ElementIdEq("keep")));
  EXPECT_TRUE(root.entityHandle().all_of<components::DirtyFlagsComponent>());

  // Programmatic (non-source-backed) fallback removes surviving elements and marks parent dirty.
  SVGDocument programmatic;
  SVGRectElement p1 = SVGRectElement::Create(programmatic);
  p1.setId("p1");
  SVGRectElement p2 = SVGRectElement::Create(programmatic);
  p2.setId("p2");
  SVGRectElement pKeep = SVGRectElement::Create(programmatic);
  pKeep.setId("pKeep");
  programmatic.svgElement().appendChild(p1);
  programmatic.svgElement().appendChild(p2);
  programmatic.svgElement().appendChild(pKeep);
  programmatic.registry().clear<components::DirtyFlagsComponent>();

  const std::vector<SVGElement> progBatch = {programmatic.svgElement(), p1, p2, p1};
  const xml::ApplySourceEditResult progResult = programmatic.removeElements(progBatch);
  EXPECT_FALSE(progResult.applied);
  EXPECT_THAT(progResult.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(programmatic.querySelector("#p1"), Eq(std::nullopt));
  EXPECT_THAT(programmatic.querySelector("#p2"), Eq(std::nullopt));
  EXPECT_THAT(programmatic.querySelector("#pKeep"), Optional(ElementIdEq("pKeep")));
  EXPECT_TRUE(programmatic.svgElement().entityHandle().all_of<components::DirtyFlagsComponent>());
}

TEST(SVGDocument, SettingsOwnUserAgentStylesheetAcrossLocalBufferLifetime) {
  auto makeSettingsFromTemporaryBuffer = []() {
    std::string localStylesheet =
        "@namespace url(http://www.w3.org/2000/svg);\n"
        "/* exceed small-string inline storage so Settings must own heap bytes */\n"
        "rect { opacity: 0.25; }\n";
    SVGDocument::Settings settings;
    settings.userAgentStylesheet = localStylesheet;
    localStylesheet.assign(localStylesheet.size(), 'x');
    return settings;
  };

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" width="10" height="10"/></svg>)",
      warnings, parser::SVGParser::Options{}, makeSettingsFromTemporaryBuffer());
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument parsedDoc = std::move(parsed).result();
  const SVGElement parsedRect = parsedDoc.querySelector("#r").value();
  EXPECT_THAT(parsedRect.getComputedStyle().opacity.get(), Optional(0.25));

  SVGDocument constructedDoc(makeSettingsFromTemporaryBuffer());
  SVGRectElement constructedRect = SVGRectElement::Create(constructedDoc);
  constructedDoc.svgElement().appendChild(constructedRect);
  EXPECT_THAT(constructedRect.getComputedStyle().opacity.get(), Optional(0.25));
}

// An element without an id keeps its entity and typed state when a sibling is inserted before it,
// and structural selectors are evaluated again for the elements that remain.
TEST(SVGDocument, SourceInsertionKeepsSiblingElementsAndRestylesThem) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><style>rect:first-child { opacity: .2 } "
      "circle + rect { opacity: .6 }</style><g><rect width='4' height='5' "
      "transform='translate(3)'/><ellipse/></g></svg>");
  SVGElement rect = document.querySelector("rect").value();
  const SVGElement ellipse = document.querySelector("ellipse").value();
  EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(.2));

  const FileOffset insertion = FileOffset::Offset(document.source().find("<rect"));
  const xml::ApplySourceEditResult inserted = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{insertion, insertion},
      .replacement = "<circle/>",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_THAT(inserted.diagnostic, Eq(std::nullopt));

  EXPECT_THAT(document.querySelector("rect"), Optional(IsElement(rect)));
  EXPECT_THAT(document.querySelector("ellipse"), Optional(IsElement(ellipse)));
  EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(.6));
  EXPECT_THAT(rect.cast<SVGRectElement>().width(), LengthIs(4.0, Lengthd::Unit::None));
  EXPECT_THAT(rect.cast<SVGGraphicsElement>().transform(),
              Eq(Transform2d::Translate(Vector2d(3, 0))));

  ASSERT_THAT(ReplaceInSource(document, "<circle/>", "<rect/>").diagnostic, Eq(std::nullopt));

  EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(1.0));
  EXPECT_THAT(document.querySelector("rect"), Optional(testing::Not(IsElement(rect))));

  ASSERT_THAT(ReplaceInSource(document, "<rect/>", "").diagnostic, Eq(std::nullopt));

  EXPECT_THAT(document.querySelector("rect"), Optional(IsElement(rect)));
  EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(.2));
}

// A kept <style> is older than one inserted before it, but still comes later in the cascade.
TEST(SVGDocument, SourceInsertionBeforeStylesheetKeepsCascadeOrder) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><title/><style>rect { opacity: .2 }</style>"
      "<rect/></svg>");
  const SVGElement style = document.querySelector("style").value();
  const SVGElement rect = document.querySelector("rect").value();

  ASSERT_THAT(
      ReplaceInSource(document, "<title/>", "<style>rect { opacity: .6; stroke-width: 3 }</style>")
          .diagnostic,
      Eq(std::nullopt));

  EXPECT_THAT(document.svgElement().firstChild()->nextSibling(), Optional(IsElement(style)));
  EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(.2));
  EXPECT_THAT(rect.getComputedStyle().strokeWidth.get(), Optional(Lengthd(3)));
}

TEST(SVGDocument, SourceEditAddsTheFirstChildOfAnElement) {
  /// All views refer to string literals.
  struct TestCase {
    std::string_view before;
    std::string_view after;
  };
  for (const TestCase& test : {
           TestCase{"", ""},
           TestCase{"<g id='g'>", "</g>"},
           TestCase{"<rect/>", ""},
           TestCase{"<!--c-->", ""},
       }) {
    SCOPED_TRACE(std::string(test.before) + "^" + std::string(test.after));
    const std::string start = "<svg xmlns='http://www.w3.org/2000/svg'>" + std::string(test.before);
    const std::string_view added = "<rect id='t' width='4' height='4' fill='lime'/>";
    auto document = ParseSVG(start + std::string(test.after) + "</svg>");
    const auto replace = [&document, &start](std::size_t length, std::string_view text) {
      return document.applySourceEdit(
          xml::XMLEditIntent{.range = SourceRange{FileOffset::Offset(start.size()),
                                                  FileOffset::Offset(start.size() + length)},
                             .replacement = std::string(text),
                             .sourceVersion = document.sourceVersion()});
    };

    EXPECT_THAT(replace(0, added).diagnostic, Eq(std::nullopt));
    ASSERT_THAT(document.querySelector("#t"), testing::Ne(std::nullopt));
    EXPECT_THAT(document.querySelector("#t")->type(), Eq(ElementType::Rect));

    EXPECT_THAT(replace(added.size(), "").diagnostic, Eq(std::nullopt));
    EXPECT_THAT(document.querySelector("#t"), Eq(std::nullopt));
  }
}

TEST(SVGDocument, SourceEditAtTheStartOfTextReachesTheDocument) {
  const std::string start = "<svg xmlns='http://www.w3.org/2000/svg'><text>";
  auto document = ParseSVG(start + "ab</text></svg>");

  const auto result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start.size()), FileOffset::Offset(start.size())},
      .replacement = "c",
      .sourceVersion = document.sourceVersion()});

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("text")->cast<SVGTextElement>().textContent(), Eq("cab"));
}

TEST(SVGDocument, SourceEditAtTheStartOfAStylesheetReachesTheDocument) {
  const std::string start = "<svg xmlns='http://www.w3.org/2000/svg'><rect/><style>";
  auto document = ParseSVG(start + "circle { fill: red }</style></svg>");

  const auto result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start.size()), FileOffset::Offset(start.size())},
      .replacement = "rect { stroke-width: 3 } ",
      .sourceVersion = document.sourceVersion()});

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("rect")->getComputedStyle().strokeWidth.get(),
              Optional(Lengthd(3)));
}

TEST(SVGDocument, ElementTypedIntoWhitespaceAppearsWhenItIsComplete) {
  /// All views refer to string literals.
  struct TestCase {
    std::string_view before;
    std::string_view after;
  };
  for (const TestCase& test : {
           TestCase{"<g id='g'>", "\n  </g>"},
           TestCase{"<g id='g'>\n  ", "</g>"},
           TestCase{"<g id='g'>\n  ", "\n</g>"},
       }) {
    SCOPED_TRACE(std::string(test.before) + "^" + std::string(test.after));
    std::string source = "<svg xmlns='http://www.w3.org/2000/svg'>" + std::string(test.before);
    auto document = ParseSVG(source + std::string(test.after) + "</svg>");
    const SVGElement group = document.querySelector("#g").value();
    const std::string_view typed = "<rect id='t' width='4' height='4'/>";

    for (std::size_t i = 0; i < typed.size(); ++i) {
      const auto result = document.applySourceEdit(xml::XMLEditIntent{
          .range =
              SourceRange{FileOffset::Offset(source.size()), FileOffset::Offset(source.size())},
          .replacement = std::string(typed.substr(i, 1)),
          .sourceVersion = document.sourceVersion()});
      source += typed[i];

      const bool complete = i + 1 == typed.size();
      EXPECT_THAT(result.applied, testing::IsTrue());
      EXPECT_THAT(result.diagnostic.has_value(), Eq(!complete)) << source;
      EXPECT_THAT(document.querySelector("rect").has_value(), Eq(complete)) << source;
      EXPECT_THAT(document.querySelector("#g"), Optional(group));
    }
    EXPECT_THAT(document.querySelector("#t")->parentElement(), Optional(group));
  }
}

TEST(SVGDocument, DeletedTextReachesTheDocumentAndCanBeTypedAgain) {
  const auto textOf = [](const SVGElement& element) {
    return element.type() == ElementType::Text ? element.cast<SVGTextElement>().textContent()
                                               : DescriptiveText(element);
  };
  for (const std::string_view tag : {"text", "title", "desc", "metadata"}) {
    SCOPED_TRACE(tag);
    const std::string start =
        "<svg xmlns='http://www.w3.org/2000/svg'><" + std::string(tag) + " id='t'>";
    auto document = ParseSVG(start + "old</" + std::string(tag) + "></svg>");
    const SVGElement element = document.querySelector("#t").value();
    const auto replace = [&document](std::size_t offset, std::size_t length,
                                     std::string_view text) {
      return document.applySourceEdit(xml::XMLEditIntent{
          .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + length)},
          .replacement = std::string(text),
          .sourceVersion = document.sourceVersion()});
    };

    EXPECT_THAT(replace(start.size(), 3, "").diagnostic, Eq(std::nullopt));
    EXPECT_THAT(textOf(element), Eq(""));
    EXPECT_THAT(replace(start.size(), 0, "n").diagnostic, Eq(std::nullopt));
    EXPECT_THAT(textOf(element), Eq("n"));
    EXPECT_THAT(replace(start.size() + 1, 0, "ew").diagnostic, Eq(std::nullopt));
    EXPECT_THAT(textOf(element), Eq("new"));
    EXPECT_THAT(document.querySelector("#t"), Optional(element));
  }
}

TEST(SVGDocument, DeletedStylesheetNoLongerApplies) {
  const std::string start = "<svg xmlns='http://www.w3.org/2000/svg'><rect/><style>";
  const std::string_view rule = "rect { stroke-width: 3 }";
  auto document = ParseSVG(start + std::string(rule) + "</style></svg>");
  const SVGElement rect = document.querySelector("rect").value();
  ASSERT_THAT(rect.getComputedStyle().strokeWidth.get(), Optional(Lengthd(3)));
  const auto replace = [&document, &start](std::size_t length, std::string_view text) {
    return document.applySourceEdit(
        xml::XMLEditIntent{.range = SourceRange{FileOffset::Offset(start.size()),
                                                FileOffset::Offset(start.size() + length)},
                           .replacement = std::string(text),
                           .sourceVersion = document.sourceVersion()});
  };

  EXPECT_THAT(replace(rule.size(), "").diagnostic, Eq(std::nullopt));
  EXPECT_THAT(rect.getComputedStyle().strokeWidth.get(), Optional(Lengthd(1)));
  EXPECT_THAT(replace(0, rule).diagnostic, Eq(std::nullopt));
  EXPECT_THAT(rect.getComputedStyle().strokeWidth.get(), Optional(Lengthd(3)));
}

TEST(SVGDocument, ContentAddedWithTheEndOfTheTagReachesTheDocument) {
  const std::string start = "<svg xmlns='http://www.w3.org/2000/svg'><g";
  auto document = ParseSVG(start + "/></svg>");
  const SVGElement group = document.querySelector("g").value();

  const auto result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start.size()), FileOffset::Offset(start.size() + 2)},
      .replacement = " id='a'><rect/></g>",
      .sourceVersion = document.sourceVersion()});

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#a"), Optional(group));
  ASSERT_THAT(document.querySelector("rect"), testing::Ne(std::nullopt));
  EXPECT_THAT(document.querySelector("rect")->parentElement(), Optional(group));
}

TEST(SVGDocument, SpanTypedIntoTextReachesTheDocument) {
  const std::string start = "<svg xmlns='http://www.w3.org/2000/svg'><text>a";
  auto document = ParseSVG(start + "b</text></svg>");
  const SVGElement text = document.querySelector("text").value();

  const auto result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start.size()), FileOffset::Offset(start.size())},
      .replacement = "<tspan>c</tspan>",
      .sourceVersion = document.sourceVersion()});

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(text.cast<SVGTextElement>().textContent(), Eq("acb"));
  const SVGElement span = document.querySelector("tspan").value();
  EXPECT_THAT(span.parentElement(), Optional(text));
  EXPECT_THAT(span.cast<SVGTSpanElement>().textContent(), Eq("c"));
}

// One edit can rebind a prefix on a parent and leave a child that uses it untouched. The child
// keeps its node but is matched and rendered by its new namespace.
TEST(SVGDocument, SourceEditRebindingAPrefixUpdatesUntouchedChildren) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><g id='g' "
      "xmlns:s='http://www.w3.org/2000/svg'><title/><s:rect width='4' height='5'/></g></svg>");
  const SVGElement rect = document.querySelector("#g")->lastChild().value();
  ASSERT_EQ(rect.type(), ElementType::Rect);

  const xml::ApplySourceEditResult result = ReplaceInSource(
      document, "http://www.w3.org/2000/svg'><title/>", "http://example.test/foreign'>");

  ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(result.scope, xml::ReparseScope::ElementSubtree);
  const SVGElement child = document.querySelector("#g")->firstChild().value();
  EXPECT_THAT(child, IsElement(rect));
  EXPECT_EQ(child.type(), ElementType::Unknown);
}

// Reading the group again puts its line breaks into the XML tree, next to the new element.
TEST(SVGDocument, ElementInsertedIntoGroupReadAgainCanBeEditedInTheSource) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'>\n  <g id='g'>\n    <rect/>\n  </g>\n</svg>");
  const auto replace = [&document](std::string_view needle, std::string_view replacement) {
    const std::size_t start = document.source().find(needle);
    return document.applySourceEdit(xml::XMLEditIntent{
        .range = {FileOffset::Offset(start), FileOffset::Offset(start + needle.size())},
        .replacement = std::string(replacement),
        .sourceVersion = document.sourceVersion()});
  };
  ASSERT_THAT(replace("<rect/>", "<rect/><rect/>").diagnostic, Eq(std::nullopt));
  SVGElement added = SVGRectElement::Create(document);
  added.setAttribute("fill", "red");
  document.querySelector("#g")->appendChild(added);

  EXPECT_THAT(replace("red", "lime").diagnostic, Eq(std::nullopt));

  EXPECT_THAT(added.getAttribute("fill"), Optional(RcString("lime")));
}

/// A change to `#e`, a child of `#from`, and the content of the root element that must follow.
/// All views refer to string literals.
struct KeptTextCase {
  std::string_view name;                     ///< Test name suffix.
  std::string_view content;                  ///< Content of `#e`, including its own tag.
  std::string_view expected;                 ///< `#e` in the source afterwards.
  std::function<void(SVGDocument&)> change;  ///< Change that ends with `#e` in `#to`.

  friend void PrintTo(const KeptTextCase& testCase, std::ostream* os) { *os << testCase.name; }
};

SVGElement ElementById(SVGDocument& document, std::string_view id) {
  return document.querySelector("#" + std::string(id)).value();
}

/// Change the text that a `<text>` or `<style>` element stores, but not its source.
void SetStoredText(SVGDocument& document, std::string_view id) {
  SVGElement element = ElementById(document, id);
  if (element.isa<SVGStyleElement>()) {
    element.cast<SVGStyleElement>().setContents("dom");
  } else {
    element.cast<SVGTextElement>().appendText("dom");
  }
}

/// Remove `#e` and insert it into `#to`.
void RemoveAndInsert(SVGDocument& document) {
  SVGElement element = ElementById(document, "e");
  element.remove();
  ElementById(document, "to").appendChild(element);
}

class SVGDocumentKeptTextTest : public testing::TestWithParam<KeptTextCase> {};

TEST_P(SVGDocumentKeptTextTest, SourceHasAllText) {
  const auto source = [](std::string_view from, std::string_view to) {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\"><g id=\"from\">" + std::string(from) +
           "</g><g id=\"to\">" + std::string(to) + "</g></svg>";
  };
  SVGDocument document = ParseSVG(source(GetParam().content, ""));

  GetParam().change(document);

  EXPECT_THAT(document.source(), Eq(source("", GetParam().expected)));
}

constexpr std::string_view kMixedText =
    R"(<text id="e">One<tspan id="s">two</tspan>three<tspan>four</tspan>five</text>)";

INSTANTIATE_TEST_SUITE_P(
    Insertions, SVGDocumentKeptTextTest,
    testing::Values(
        KeptTextCase{"mixed_text", kMixedText, kMixedText, RemoveAndInsert},
        KeptTextCase{"two_moves", kMixedText, kMixedText,
                     [](SVGDocument& document) {
                       RemoveAndInsert(document);
                       RemoveAndInsert(document);
                     }},
        KeptTextCase{"cdata_and_entities", R"(<text id="e">a &lt; b<![CDATA[c < d]]></text>)",
                     R"(<text id="e">a &lt; bc &lt; d</text>)", RemoveAndInsert},
        KeptTextCase{
            "text_path", R"(<text id="e">a<textPath href="#p">b<tspan/>c</textPath>d</text>)",
            R"(<text id="e">a<textPath href="#p">b<tspan/>c</textPath>d</text>)", RemoveAndInsert},
        KeptTextCase{"metadata", R"(<metadata id="e">a<x>b</x>c</metadata>)",
                     R"(<metadata id="e">ac<x/></metadata>)", RemoveAndInsert},
        KeptTextCase{"title_in_group", R"(<g id="e"><title>a</title><desc>b</desc></g>)",
                     R"(<g id="e"><title>a</title><desc>b</desc></g>)", RemoveAndInsert},
        KeptTextCase{"style_cdata", R"(<style id="e">a{}<![CDATA[g > a{}]]></style>)",
                     R"(<style id="e">a{}g &gt; a{}</style>)", RemoveAndInsert},
        KeptTextCase{
            "spaces",
            "<text id=\"e\" xml:space=\"preserve\"> a\n<tspan id=\"s\"> b </tspan> c </text>",
            "<text id=\"e\" xml:space=\"preserve\"> a\n<tspan id=\"s\"> b </tspan> c </text>",
            RemoveAndInsert},
        KeptTextCase{
            "spaces_and_changed_child",
            "<text id=\"e\" xml:space=\"preserve\"> a\n<tspan id=\"s\"> b </tspan> c </text>",
            "<text id=\"e\" xml:space=\"preserve\"> a\n<tspan id=\"s\"> d </tspan> c  e</text>",
            [](SVGDocument& document) {
              ElementById(document, "s").cast<SVGTSpanElement>().setTextContent(" d ");
              ElementById(document, "e").cast<SVGTextElement>().appendText(" e");
              RemoveAndInsert(document);
            }},
        KeptTextCase{"remove_elements", kMixedText, kMixedText,
                     [](SVGDocument& document) {
                       const SVGElement element = ElementById(document, "e");
                       document.removeElements(std::array{element});
                       ElementById(document, "to").appendChild(element);
                     }},
        KeptTextCase{"changed_while_removed", kMixedText,
                     R"(<text id="e">One<tspan id="s">new &amp; more</tspan>three)"
                     R"(<tspan>four</tspan>five!</text>)",
                     [](SVGDocument& document) {
                       SVGElement element = ElementById(document, "e");
                       SVGElement span = ElementById(document, "s");
                       element.remove();
                       span.cast<SVGTSpanElement>().setTextContent("new & more");
                       element.cast<SVGTextElement>().appendText("!");
                       ElementById(document, "to").appendChild(element);
                     }},
        KeptTextCase{"changed_before_removal", kMixedText, R"(<text id="e">new</text>)",
                     [](SVGDocument& document) {
                       SVGElement element = ElementById(document, "e");
                       for (SVGElement span : element.querySelectorAll("tspan")) {
                         span.cast<SVGTSpanElement>().setTextContent("");
                       }
                       element.cast<SVGTextElement>().setTextContent("new");
                       RemoveAndInsert(document);
                     }},
        KeptTextCase{"new_elements", "",
                     R"(<text>One<tspan>two</tspan>three</text><title>name</title>)"
                     R"(<style>a{}</style>)",
                     [](SVGDocument& document) {
                       SVGTextElement text = SVGTextElement::Create(document);
                       SVGTSpanElement span = SVGTSpanElement::Create(document);
                       text.appendText("One");
                       span.setTextContent("two");
                       text.appendChild(span);
                       text.appendText("three");
                       SVGTitleElement title = SVGTitleElement::Create(document);
                       title.setTextContent("name");
                       SVGStyleElement style = SVGStyleElement::Create(document);
                       style.setContents("a{}");
                       SVGElement to = ElementById(document, "to");
                       to.appendChild(text);
                       to.appendChild(title);
                       to.appendChild(style);
                     }},
        KeptTextCase{"from_created_parent", "", "<text>a</text>",
                     [](SVGDocument& document) {
                       SVGGElement group = SVGGElement::Create(document);
                       SVGTextElement text = SVGTextElement::Create(document);
                       text.setTextContent("a");
                       group.appendChild(text);
                       ElementById(document, "to").appendChild(text);
                     }},
        KeptTextCase{"changed_in_created_parent", R"(<text id="e">a</text>)",
                     R"(<text id="e">a!</text>)",
                     [](SVGDocument& document) {
                       SVGGElement group = SVGGElement::Create(document);
                       SVGElement element = ElementById(document, "e");
                       element.remove();
                       group.appendChild(element);
                       element.cast<SVGTextElement>().appendText("!");
                       ElementById(document, "to").appendChild(element);
                     }},
        KeptTextCase{"deleted_in_source", kMixedText, kMixedText,
                     [](SVGDocument& document) {
                       SVGElement element = ElementById(document, "e");
                       (void)ReplaceInSource(document, kMixedText, "");
                       ElementById(document, "to").appendChild(element);
                     }},
        KeptTextCase{"replaced_after_invalid_sibling",
                     R"(<g id="e"><rect/><text id="s">old</text></g>)",
                     R"(<g id="e"><rect fill="%"/><text id="s">new</text></g>)",
                     [](SVGDocument& document) {
                       ElementById(document, "s").cast<SVGTextElement>().setTextContent("dom");
                       (void)ReplaceInSource(document, R"(<rect/><text id="s">dom</text>)",
                                             R"(<rect fill="%"/><text id="s">new</text>)");
                       RemoveAndInsert(document);
                     }},
        KeptTextCase{"appended_and_replaced_after_invalid_sibling",
                     R"(<g id="e"><rect/><text id="s">old</text></g>)",
                     R"(<g id="e"><rect fill="%"/><text id="s">new</text></g>)",
                     [](SVGDocument& document) {
                       SetStoredText(document, "s");
                       (void)ReplaceInSource(document, R"(<rect/><text id="s">old</text>)",
                                             R"(<rect fill="%"/><text id="s">new</text>)");
                       RemoveAndInsert(document);
                     }},
        KeptTextCase{"style_replaced_after_invalid_sibling",
                     R"(<g id="e"><rect/><style id="s">old</style></g>)",
                     R"(<g id="e"><rect fill="%"/><style id="s">new</style></g>)",
                     [](SVGDocument& document) {
                       SetStoredText(document, "s");
                       (void)ReplaceInSource(document, R"(<rect/><style id="s">old</style>)",
                                             R"(<rect fill="%"/><style id="s">new</style>)");
                       RemoveAndInsert(document);
                     }},
        KeptTextCase{"text_deleted_in_source", R"(<text id="e">old</text>)", R"(<text id="e"/>)",
                     [](SVGDocument& document) {
                       (void)ReplaceInSource(document, "old", "");
                       RemoveAndInsert(document);
                     }},
        KeptTextCase{"changed_text_deleted_in_source", R"(<text id="e">old</text>)",
                     R"(<text id="e"/>)",
                     [](SVGDocument& document) {
                       ElementById(document, "e").cast<SVGTextElement>().setTextContent("dom");
                       (void)ReplaceInSource(document, "dom", "");
                       RemoveAndInsert(document);
                     }},
        KeptTextCase{"changed_text_deleted_with_span_edit", R"(<text id="e">old</text>)",
                     R"(<text id="e"/>)",
                     [](SVGDocument& document) {
                       SVGElement element = ElementById(document, "e");
                       element.cast<SVGTextElement>().setTextContent("dom");
                       (void)document.replaceElementTextSpans(
                           element, std::array{xml::XMLTextSpanEdit{
                                        .startOffset = 0, .endOffset = 3, .replacement = ""}});
                       RemoveAndInsert(document);
                     }},
        KeptTextCase{"text_deleted_after_invalid_sibling",
                     R"(<g id="e"><rect/><text id="s">old</text></g>)",
                     R"(<g id="e"><rect fill="%"/><text id="s"/></g>)",
                     [](SVGDocument& document) {
                       (void)ReplaceInSource(document, R"(<rect/><text id="s">old</text>)",
                                             R"(<rect fill="%"/><text id="s"></text>)");
                       RemoveAndInsert(document);
                     }},
        KeptTextCase{"title_deleted_in_other_namespace",
                     R"(<g id="e" xmlns="urn:x"><title id="s">old</title></g>)",
                     R"(<g id="e" xmlns="urn:x"><title id="s"/></g>)",
                     [](SVGDocument& document) {
                       (void)ReplaceInSource(document, R"(<title id="s">old</title>)",
                                             R"(<title id="s"></title>)");
                       RemoveAndInsert(document);
                     }},
        KeptTextCase{"text_xml_cannot_represent", "", "<text/>",
                     [](SVGDocument& document) {
                       SVGTextElement text = SVGTextElement::Create(document);
                       text.setTextContent("\x01");
                       ElementById(document, "to").appendChild(text);
                     }}),
    [](const testing::TestParamInfo<KeptTextCase>& info) { return std::string(info.param.name); });

/// When a new element gets its content, and where it is inserted.
enum class CreatedContentOrder { SetThenInsert, InsertThenSet, SetThenInsertInNewGroup };

/// An element type and the setter that gives a new element its content.
/// All views refer to string literals.
struct CreatedContentCase {
  std::string_view name;     ///< Test name prefix.
  std::string_view content;  ///< Content to set.
  std::string_view source;   ///< Source of the element with that content.
  /// Creates the element, sets its content and inserts it. Returns its `textContent`.
  std::function<RcString(SVGDocument&, std::string_view, CreatedContentOrder)> insert;

  friend void PrintTo(const CreatedContentCase& testCase, std::ostream* os) {
    *os << testCase.name;
  }
};

/// Returns a \ref CreatedContentCase::insert function for \p T, which uses \p setter.
template <typename T, typename Setter>
auto InsertCreated(Setter setter) {
  return [setter](SVGDocument& document, std::string_view content, CreatedContentOrder order) {
    T element = T::Create(document);
    if (order != CreatedContentOrder::InsertThenSet) {
      (element.*setter)(content);
    }
    if (order == CreatedContentOrder::SetThenInsertInNewGroup) {
      SVGGElement group = SVGGElement::Create(document);
      group.appendChild(element);
      document.svgElement().appendChild(group);
    } else {
      document.svgElement().appendChild(element);
    }
    if (order == CreatedContentOrder::InsertThenSet) {
      (element.*setter)(content);
    }
    return element.textContent();
  };
}

class SVGDocumentCreatedContentTest
    : public testing::TestWithParam<std::tuple<CreatedContentCase, CreatedContentOrder>> {};

TEST_P(SVGDocumentCreatedContentTest, ContentIsKept) {
  const auto& [testCase, order] = GetParam();
  SVGDocument document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r"/></svg>)");

  EXPECT_THAT(testCase.insert(document, testCase.content, order), Eq(testCase.content));

  // `setContents` does not write to the source.
  if (order != CreatedContentOrder::InsertThenSet || testCase.name != "style_contents") {
    EXPECT_THAT(document.source(), testing::HasSubstr(testCase.source));
  }
  const bool isStyle = testCase.source.starts_with("<style>");
  EXPECT_THAT(ElementById(document, "r").getComputedStyle().fill.get(),
              Optional(PaintServer(
                  PaintServer::Solid(css::Color(css::RGBA(0, isStyle ? 0xFF : 0, 0, 0xFF))))));
}

std::string CreatedContentTestName(
    const testing::TestParamInfo<SVGDocumentCreatedContentTest::ParamType>& info) {
  constexpr std::array<std::string_view, 3> kOrders{"_set_then_insert", "_insert_then_set",
                                                    "_set_then_insert_in_new_group"};
  return std::string(std::get<0>(info.param).name)
      .append(kOrders[static_cast<std::size_t>(std::get<1>(info.param))]);
}

INSTANTIATE_TEST_SUITE_P(
    NewElements, SVGDocumentCreatedContentTest,
    testing::Combine(
        testing::Values(
            CreatedContentCase{"style_contents", "rect { fill: lime }",
                               "<style>rect { fill: lime }</style>",
                               InsertCreated<SVGStyleElement>(&SVGStyleElement::setContents)},
            CreatedContentCase{"style_text_content", "rect { fill: lime }",
                               "<style>rect { fill: lime }</style>",
                               InsertCreated<SVGStyleElement>(&SVGStyleElement::setTextContent)},
            CreatedContentCase{"text", "hello", "<text>hello</text>",
                               InsertCreated<SVGTextElement>(&SVGTextElement::setTextContent)},
            CreatedContentCase{"title", "hello", "<title>hello</title>",
                               InsertCreated<SVGTitleElement>(&SVGTitleElement::setTextContent)},
            CreatedContentCase{"desc", "hello", "<desc>hello</desc>",
                               InsertCreated<SVGDescElement>(&SVGDescElement::setTextContent)},
            CreatedContentCase{
                "metadata", "hello", "<metadata>hello</metadata>",
                InsertCreated<SVGMetadataElement>(&SVGMetadataElement::setTextContent)}),
        testing::Values(CreatedContentOrder::SetThenInsert, CreatedContentOrder::InsertThenSet,
                        CreatedContentOrder::SetThenInsertInNewGroup)),
    CreatedContentTestName);

TEST(SVGDocument, RemovedAndInsertedStyleKeepsAllRules) {
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><style>rect{opacity:.2}<!--x-->)"
               R"(<![CDATA[rect{stroke-width:3}]]></style><rect/></svg>)");
  SVGElement style = document.querySelector("style").value();

  style.remove();
  document.svgElement().appendChild(style);

  const SVGElement rect = document.querySelector("rect").value();
  EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(.2));
  EXPECT_THAT(rect.getComputedStyle().strokeWidth.get(), Optional(Lengthd(3)));
}

TEST(SVGDocument, RemovedAndInsertedStyleKeepsMediaCondition) {
  for (const int sizeAtRemoval : {800, 200}) {
    SCOPED_TRACE(sizeAtRemoval);
    auto document = ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg'><style media='(min-width: 500px)'>"
        "rect{opacity:.2}</style><rect/></svg>");
    SVGElement style = document.querySelector("style").value();
    const SVGElement rect = document.querySelector("rect").value();
    document.setCanvasSize(sizeAtRemoval, sizeAtRemoval);
    ASSERT_THAT(rect.getComputedStyle().opacity.get(), Optional(sizeAtRemoval == 800 ? .2 : 1.0));

    style.remove();
    document.svgElement().appendChild(style);

    document.setCanvasSize(800, 800);
    EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(.2));
    document.setCanvasSize(200, 200);
    EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(1.0));
  }
}

/// The XML node of `#e`.
xml::XMLNode XmlElement(SVGDocument& document) {
  return xml::XMLNode::TryCast(ElementById(document, "e").entityHandle()).value();
}

/// Set the text of `#e` through the DOM.
void SetText(SVGDocument& document, std::string_view text) {
  SVGElement element = ElementById(document, "e");
  switch (element.type()) {
    case ElementType::Title: element.cast<SVGTitleElement>().setTextContent(text); return;
    case ElementType::Desc: element.cast<SVGDescElement>().setTextContent(text); return;
    case ElementType::Metadata: element.cast<SVGMetadataElement>().setTextContent(text); return;
    case ElementType::Style: element.cast<SVGStyleElement>().setTextContent(text); return;
    default: element.cast<SVGTextContentElement>().setTextContent(text); return;
  }
}

/// Add a text node to the XML tree of `#e`.
void AddTreeText(SVGDocument& document, std::string_view text) {
  xml::XMLDocument tree = document.xmlDocument();
  XmlElement(document).appendChild(xml::XMLNode::CreateDataNode(tree, text));
}

/// One row of the table at \ref components::TreeHoldsText. The element has the text "old" first.
/// All views refer to string literals.
struct TextStateCase {
  std::string_view name;                     ///< Test name suffix.
  std::function<void(SVGDocument&)> change;  ///< Changes the text of `#e`.
  std::string_view expected;                 ///< Text that inserting `#e` again writes.

  friend void PrintTo(const TextStateCase& testCase, std::ostream* os) { *os << testCase.name; }
};

/// Where the text of the element is before the change.
enum class TextPlace {
  Parsed,          ///< Only stored.
  Inserted,        ///< Also in the XML tree, because the element was removed and inserted.
  EditedInSource,  ///< Also in the XML tree, because its parent was read again.
};

class SVGDocumentTextStateTest
    : public testing::TestWithParam<std::tuple<TextStateCase, std::string_view, TextPlace>> {};

TEST_P(SVGDocumentTextStateTest, LastChangeIsWritten) {
  const auto& [testCase, tag, place] = GetParam();
  const std::string start = "<" + std::string(tag) + " id=\"e\"";
  const std::string end = "</" + std::string(tag) + ">";
  SVGDocument document = ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><g id='from'>" + start +
                                  ">old" + end + "</g><g id='to'/></svg>");
  if (place == TextPlace::Inserted) {
    RemoveAndInsert(document);
  } else if (place == TextPlace::EditedInSource) {
    ASSERT_THAT(ReplaceInSource(document, end, end + "<g/>"), WasApplied());
  }
  if (place != TextPlace::Parsed) {
    ASSERT_THAT(XmlElement(document).firstChild(), Optional(testing::_));
  }

  testCase.change(document);

  const std::string expected(testCase.expected);

  // The second round starts from what the first one wrote.
  for (const std::string_view round : {"first", "second"}) {
    SCOPED_TRACE(round);
    RemoveAndInsert(document);
    EXPECT_THAT(document.source(),
                testing::HasSubstr(start + (expected.empty() ? "/>" : ">" + expected + end)));
  }
}

std::string TextStateTestName(
    const testing::TestParamInfo<SVGDocumentTextStateTest::ParamType>& info) {
  constexpr std::array<std::string_view, 3> kPlaces{"parsed", "inserted", "edited_in_source"};
  const auto& [testCase, tag, place] = info.param;
  return std::string(testCase.name) + "_" + std::string(tag) + "_" +
         std::string(kPlaces[static_cast<std::size_t>(place)]);
}

INSTANTIATE_TEST_SUITE_P(
    States, SVGDocumentTextStateTest,
    testing::Combine(
        testing::Values(
            TextStateCase{"unchanged", [](SVGDocument&) {}, "old"},
            TextStateCase{"dom", [](SVGDocument& document) { SetText(document, "dom"); }, "dom"},
            TextStateCase{"dom_emptied", [](SVGDocument& document) { SetText(document, ""); }, ""},
            TextStateCase{"source",
                          [](SVGDocument& document) {
                            ASSERT_THAT(ReplaceInSource(document, "old", "new"), WasApplied());
                          },
                          "new"},
            TextStateCase{"source_emptied",
                          [](SVGDocument& document) {
                            ASSERT_THAT(ReplaceInSource(document, "old", ""), WasApplied());
                          },
                          ""},
            TextStateCase{"dom_then_source",
                          [](SVGDocument& document) {
                            SetText(document, "dom");
                            ASSERT_THAT(ReplaceInSource(document, "dom", "new"), WasApplied());
                          },
                          "new"},
            TextStateCase{"source_then_dom",
                          [](SVGDocument& document) {
                            ASSERT_THAT(ReplaceInSource(document, "old", "new"), WasApplied());
                            SetText(document, "dom");
                          },
                          "dom"},
            TextStateCase{"dom_then_tree",
                          [](SVGDocument& document) {
                            SetText(document, "dom");
                            AddTreeText(document, "tree");
                          },
                          "tree"},
            TextStateCase{"tree_then_dom",
                          [](SVGDocument& document) {
                            AddTreeText(document, "tree");
                            SetText(document, "dom");
                          },
                          "dom"},
            TextStateCase{"tree_then_old_text_in_dom",
                          [](SVGDocument& document) {
                            AddTreeText(document, "tree");
                            SetText(document, "old");
                          },
                          "old"}),
        testing::Values("text", "title", "desc", "metadata", "style"),
        testing::Values(TextPlace::Parsed, TextPlace::Inserted, TextPlace::EditedInSource)),
    TextStateTestName);

// The element stores text that the source does not have.
INSTANTIATE_TEST_SUITE_P(
    StoredStyle, SVGDocumentTextStateTest,
    testing::Combine(
        testing::Values(
            TextStateCase{"stored", [](SVGDocument& document) { SetStoredText(document, "e"); },
                          "dom"},
            TextStateCase{"source_then_stored",
                          [](SVGDocument& document) {
                            ASSERT_THAT(ReplaceInSource(document, "old", "new"), WasApplied());
                            SetStoredText(document, "e");
                          },
                          "dom"},
            TextStateCase{"stored_then_source",
                          [](SVGDocument& document) {
                            SetStoredText(document, "e");
                            ASSERT_THAT(ReplaceInSource(document, "old", "new"), WasApplied());
                          },
                          "new"}),
        testing::Values("style"),
        testing::Values(TextPlace::Parsed, TextPlace::Inserted, TextPlace::EditedInSource)),
    TextStateTestName);

INSTANTIATE_TEST_SUITE_P(StoredText, SVGDocumentTextStateTest,
                         testing::Combine(testing::Values(TextStateCase{
                                              "stored_then_source",
                                              [](SVGDocument& document) {
                                                SetStoredText(document, "e");
                                                ASSERT_THAT(ReplaceInSource(document, "old", "new"),
                                                            WasApplied());
                                              },
                                              "new"}),
                                          testing::Values("text"),
                                          testing::Values(TextPlace::Parsed, TextPlace::Inserted)),
                         TextStateTestName);

INSTANTIATE_TEST_SUITE_P(StoredThenEmptied, SVGDocumentTextStateTest,
                         testing::Combine(testing::Values(TextStateCase{
                                              "stored_then_source_emptied",
                                              [](SVGDocument& document) {
                                                SetStoredText(document, "e");
                                                ASSERT_THAT(ReplaceInSource(document, "old", ""),
                                                            WasApplied());
                                              },
                                              ""}),
                                          testing::Values("text", "style"),
                                          testing::Values(TextPlace::Inserted)),
                         TextStateTestName);

/// Changes to a `<text>` whose XML tree has the text "old", and the text that is written.
class SVGDocumentTextInTreeTest : public testing::TestWithParam<TextStateCase> {};

TEST_P(SVGDocumentTextInTreeTest, LastChangeIsWritten) {
  SVGDocument document =
      ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><text id='e'>old</text><g id='to'/></svg>");
  RemoveAndInsert(document);
  ASSERT_THAT(XmlElement(document).firstChild(), Optional(testing::_));

  GetParam().change(document);
  RemoveAndInsert(document);

  EXPECT_THAT(document.source(),
              testing::HasSubstr("<text id=\"e\"" + std::string(GetParam().expected) + "</g>"));
}

INSTANTIATE_TEST_SUITE_P(
    Changes, SVGDocumentTextInTreeTest,
    testing::Values(
        TextStateCase{
            "tree_value",
            [](SVGDocument& document) { XmlElement(document).firstChild()->setValue("tree"); },
            ">tree</text>"},
        TextStateCase{"dom_then_markup_in_source",
                      [](SVGDocument& document) {
                        SetText(document, "dom");
                        ASSERT_THAT(ReplaceInSource(document, "dom", "a<tspan/>b"), WasApplied());
                      },
                      ">a<tspan/>b</text>"},
        TextStateCase{"stored_then_markup_in_source",
                      [](SVGDocument& document) {
                        SetStoredText(document, "e");
                        ASSERT_THAT(ReplaceInSource(document, "old", "a<tspan/>b"), WasApplied());
                      },
                      ">a<tspan/>b</text>"},
        TextStateCase{"dom_then_text_added_with_tag_end",
                      [](SVGDocument& document) {
                        SetText(document, "dom");
                        ASSERT_THAT(ReplaceInSource(document, "\"e\">", "\"e\">new "),
                                    WasApplied());
                      },
                      ">new dom</text>"},
        TextStateCase{"stored_then_text_added_with_tag_end",
                      [](SVGDocument& document) {
                        SetStoredText(document, "e");
                        ASSERT_THAT(ReplaceInSource(document, "\"e\">", "\"e\">new "),
                                    WasApplied());
                      },
                      ">new old</text>"},
        TextStateCase{"tree_removal",
                      [](SVGDocument& document) { XmlElement(document).firstChild()->remove(); },
                      "/>"},
        TextStateCase{"tree_removal_then_old_text_in_dom",
                      [](SVGDocument& document) {
                        XmlElement(document).firstChild()->remove();
                        SetText(document, "old");
                      },
                      ">old</text>"},
        TextStateCase{"append_nothing_then_value_of_held_node",
                      [](SVGDocument& document) {
                        xml::XMLNode held = XmlElement(document).firstChild().value();
                        ElementById(document, "e").cast<SVGTextElement>().appendText("");
                        held.setValue("tree");
                      },
                      ">tree</text>"}),
    [](const testing::TestParamInfo<TextStateCase>& info) { return std::string(info.param.name); });

// Text that was deleted in the source must not come back.
TEST(SVGDocument, RemovedElementHasNoTextAfterItsDeletionInTheSource) {
  for (const std::string_view tag : {"text", "title", "desc", "metadata", "style"}) {
    for (const bool changedInDom : {false, true}) {
      SCOPED_TRACE(std::string(tag) + (changedInDom ? " changed" : ""));
      const std::string start = "<" + std::string(tag) + " id=\"e\"";
      auto document = ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'>" + start + ">old</" +
                               std::string(tag) + "><g id='to'/></svg>");
      if (changedInDom) {
        SetText(document, "dom");
      }
      (void)ReplaceInSource(document, changedInDom ? "dom" : "old", "");

      RemoveAndInsert(document);

      EXPECT_THAT(document.source(), testing::HasSubstr(start + "/></g>"));
    }
  }
}

// The edit leaves broken markup, which is refused, so the element keeps the last accepted text.
TEST(SVGDocument, RemovedElementKeepsTextAfterRefusedEdit) {
  auto document =
      ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><text id='e'>old</text><g id='to'/></svg>");
  ASSERT_THAT(ReplaceInSource(document, "old", "one<tspan").diagnostic, testing::Ne(std::nullopt));

  RemoveAndInsert(document);

  EXPECT_THAT(document.source(), testing::HasSubstr("<text id=\"e\">old</text></g>"));
}

// Appending text must not change which elements match `:empty`.
TEST(SVGDocument, AppendedTextDecidesWhetherTheElementIsEmpty) {
  for (const std::string_view content : {"", " ", "a", "<tspan/>", " <tspan/>"}) {
    for (const std::string_view appended : {"", " ", "b"}) {
      for (const bool inserted : {false, true}) {
        SCOPED_TRACE(testing::Message() << "'" << content << "' + '" << appended << "' "
                                        << (inserted ? "inserted" : "parsed"));
        auto document = ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><text id='e'>" +
                                 std::string(content) + "</text><g id='to'/></svg>");
        if (inserted) {
          ASSERT_THAT(ReplaceInSource(document, "<g id", "<g/><g id"), WasApplied());
        }
        ElementById(document, "e").cast<SVGTextElement>().appendText(appended);

        const bool isEmpty =
            std::string(content).append(appended).find_first_not_of(' ') == std::string::npos;
        EXPECT_THAT(document.querySelector("text:empty"),
                    testing::Conditional(isEmpty, testing::Ne(std::nullopt), Eq(std::nullopt)));
      }
    }
  }
}

// The element that is inserted behind a text node gets text of its own.
TEST(SVGDocument, RemovedElementKeepsTextOfElementInsertedAfterText) {
  auto document =
      ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><text id='e'>a</text><g id='to'/></svg>");
  RemoveAndInsert(document);
  SVGTSpanElement span = SVGTSpanElement::Create(document);
  ElementById(document, "e").appendChild(span);
  ASSERT_THAT(document.setElementTextContent(span, "x"), WasApplied());

  RemoveAndInsert(document);

  EXPECT_THAT(document.source(), testing::HasSubstr("<text id=\"e\">a<tspan>x</tspan></text></g>"));
}

/// Put the text of `#e` into the XML tree, through an insertion or by reading the source again.
void PutTextIntoTree(SVGDocument& document, bool readAgain) {
  if (readAgain) {
    ASSERT_THAT(ReplaceInSource(document, "</text>", "</text><g/>"), WasApplied());
  } else {
    RemoveAndInsert(document);
  }
}

// Appending text does not change the XML tree, so the text nodes there stay.
TEST(SVGDocument, AppendedTextKeepsTextNodesOfTheTree) {
  for (const bool readAgain : {false, true}) {
    SCOPED_TRACE(readAgain ? "read again" : "inserted");
    auto document = ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg'><text id='e'>old</text><g id='to'/></svg>");
    PutTextIntoTree(document, readAgain);
    ElementById(document, "e").cast<SVGTextElement>().appendText("!");
    AddTreeText(document, "tree");

    RemoveAndInsert(document);

    EXPECT_THAT(document.source(), testing::HasSubstr("<text id=\"e\">oldtree</text></g>"));
  }
}

// setTextContent takes the text out of the tree, so the move has to match the children by their
// source ranges. Elements that were created behave like parsed ones.
TEST(SVGDocument, MoveAfterSetTextContentKeepsChildrenWithoutId) {
  for (const bool created : {false, true}) {
    SCOPED_TRACE(created ? "created" : "parsed");
    auto document =
        ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'>" +
                 std::string(created ? "" : "<g><rect/><text>a</text></g>") + "<g id='to'/></svg>");
    if (created) {
      SVGElement group = SVGGElement::Create(document);
      group.appendChild(SVGRectElement::Create(document));
      SVGTextElement text = SVGTextElement::Create(document);
      text.setTextContent("a");
      group.appendChild(text);
      document.svgElement().appendChild(group);
    }
    SVGElement rect = document.querySelector("rect").value();
    document.querySelector("text")->cast<SVGTextElement>().setTextContent("b");

    ElementById(document, "to").appendChild(rect.parentElement().value());

    EXPECT_THAT(document.source(),
                testing::HasSubstr("<g id='to'><g><rect/><text>b</text></g></g>"));
    EXPECT_THAT(document.querySelector("rect"), Optional(IsElement(rect)));
  }
}

TEST(SVGDocument, MoveOfAParentKeepsAStylesheetDisabled) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><g id='from'>\n<style>rect { fill: red }</style>\n"
      "</g><g id='to'/></svg>");
  document.querySelector("style")->cast<SVGStyleElement>().setDisabled(true);

  ElementById(document, "to").appendChild(ElementById(document, "from"));

  EXPECT_THAT(document.source(), testing::HasSubstr("<g id='to'><g id='from'>"));
  EXPECT_TRUE(document.querySelector("style")->cast<SVGStyleElement>().disabled());
}

TEST(SVGDocument, MoveOfTextWithNewSpanKeepsTheSpan) {
  auto document =
      ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><g id='from'/><g id='to'/></svg>");
  SVGTextElement text = SVGTextElement::Create(document);
  text.setTextContent("a\n");
  ElementById(document, "from").appendChild(text);
  SVGTSpanElement span = SVGTSpanElement::Create(document);
  text.appendChild(span);

  ElementById(document, "to").appendChild(text);

  EXPECT_THAT(document.source(), testing::HasSubstr("<g id='to'><text>a\n  <tspan/>\n</text></g>"));
  EXPECT_THAT(document.querySelector("tspan"), Optional(IsElement(span)));
  span.setAttribute("fill", "red");
  EXPECT_THAT(document.source(), testing::HasSubstr("a\n  <tspan fill=\"red\"/>\n</text>"));
}

TEST(SVGDocument, MoveAfterAppendedTextKeepsChildrenConnected) {
  for (const bool readAgain : {false, true}) {
    SCOPED_TRACE(readAgain ? "read again" : "inserted");
    auto document = ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg'><text id='e'>a<tspan>b</tspan></text>"
        "<g id='to'/><g id='last'/></svg>");
    PutTextIntoTree(document, readAgain);
    SVGElement span = document.querySelector("tspan").value();
    SVGElement element = ElementById(document, "e");
    element.cast<SVGTextElement>().appendText("!");

    ElementById(document, "last").appendChild(element);
    span.setAttribute("fill", "red");

    EXPECT_THAT(document.source(), testing::HasSubstr("<tspan fill=\"red\">b</tspan>"));
  }
}

TEST(SVGDocument, AppendedTextKeepsIndexesOfTextSpans) {
  for (const bool readAgain : {false, true}) {
    SCOPED_TRACE(readAgain ? "read again" : "inserted");
    auto document = ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg'><text id='e'>a<tspan>b</tspan>c</text>"
        "<g id='to'/></svg>");
    PutTextIntoTree(document, readAgain);
    SVGElement element = ElementById(document, "e");
    element.cast<SVGTextElement>().appendText("!");
    const std::array edits{xml::XMLTextSpanEdit{
        .childIndex = 0, .startOffset = 0, .endOffset = 1, .replacement = "x"}};

    EXPECT_THAT(document.replaceElementTextSpans(element, edits), WasApplied());

    EXPECT_THAT(document.source(), testing::HasSubstr(">x<tspan>b</tspan>c</text>"));
  }
}

TEST(SVGDocument, TextDeletedInDocumentWithEntitiesDoesNotComeBack) {
  auto document = ParseSVG(
      "<!DOCTYPE svg [<!ENTITY n 'W'>]><svg xmlns='http://www.w3.org/2000/svg'>"
      "<text id='e'>old</text><g id='to'/></svg>");
  (void)ReplaceInSource(document, "old", "");

  RemoveAndInsert(document);

  EXPECT_THAT(document.source(), testing::HasSubstr("<text id=\"e\"/></g>"));
}

// A refused edit of something else is not a deletion of the text.
TEST(SVGDocument, RefusedEditsOfElementWithoutSourceTextKeepDomText) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><text id='e' x='1'></text><g id='to'/></svg>");
  SetStoredText(document, "e");
  (void)ReplaceInSource(document, "='1'", "");
  (void)document.replaceElementTextSpans(
      ElementById(document, "e"),
      std::array{xml::XMLTextSpanEdit{.childIndex = 5, .startOffset = 0, .endOffset = 1}});

  RemoveAndInsert(document);

  EXPECT_THAT(document.source(), testing::HasSubstr(">dom</text></g>"));
}

// The element does not read rules of other types, so its stored text is out of date.
TEST(SVGDocument, StyleOfOtherTypeDoesNotWriteOldRules) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><style id='e'>a{}</style><g id='to'/></svg>");
  ElementById(document, "e").setAttribute("type", "text/plain");
  (void)ReplaceInSource(document, "a{}", "b{}");

  RemoveAndInsert(document);

  EXPECT_THAT(document.source(), testing::Not(testing::HasSubstr("a{}")));
}

TEST(SVGDocument, NamespaceEditReadsRulesOfStyleWhoseTypeChanged) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><g id='g'><style id='e' type='text/plain'>"
      "rect{opacity:.2}</style></g><rect/></svg>");
  ElementById(document, "e").setAttribute("type", "text/css");
  ASSERT_THAT(ReplaceInSource(document, "<g id", "<g xmlns:x='urn:x' id"), WasApplied());

  EXPECT_THAT(document.querySelector("rect")->getComputedStyle().opacity.get(), Optional(.2));
}

// Handles to children stay connected to the document, so the subtree must not be rebuilt.
TEST(SVGDocument, RemovedAndInsertedElementKeepsItsChildren) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><text id='e'>a<tspan/>b</text><g id='to'/></svg>");
  SVGElement span = document.querySelector("tspan").value();

  RemoveAndInsert(document);

  EXPECT_THAT(document.querySelector("tspan"), Optional(IsElement(span)));
  span.setAttribute("x", "4");
  EXPECT_THAT(document.source(), testing::HasSubstr("<text id=\"e\">a<tspan x=\"4\"/>b</text>"));
}

TEST(SVGDocument, RemoveSeveralElementsKeepsTheirText) {
  auto document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><text>a<tspan>b</tspan></text>)"
               R"(<g id="to"></g><title>c</title></svg>)");
  const std::array elements{document.querySelector("title").value(),
                            document.querySelector("text").value()};
  document.removeElements(elements);
  for (const SVGElement& element : elements) {
    ElementById(document, "to").appendChild(element);
  }

  EXPECT_THAT(document.source(),
              Eq(R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="to"><title>c</title>)"
                 R"(<text>a<tspan>b</tspan></text></g></svg>)"));
}

TEST(SVGDocument, RevertedInsertionKeepsTextOfTheElement) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="to"></g></svg>)");
  const std::string original(document.source());
  SVGTextElement text = SVGTextElement::Create(document);
  text.setTextContent("a");
  const xml::ApplySourceEditResult inserted =
      document.insertElement(ElementById(document, "to"), text);
  ASSERT_THAT(inserted.sourceDeltas, testing::SizeIs(1));

  const std::array<SVGElement, 1> elements{text};
  ASSERT_THAT(document.revertElementInsertions(elements, inserted.sourceDeltas), WasApplied());
  EXPECT_THAT(document.source(), Eq(original));

  ElementById(document, "to").appendChild(text);
  EXPECT_THAT(document.source(), testing::HasSubstr("<text>a</text>"));
}

TEST(SVGDocument, RemovedElementKeepsTextWithEntities) {
  auto document =
      ParseSVG(R"(<!DOCTYPE svg [<!ENTITY n "World">]><svg xmlns="http://www.w3.org/2000/svg">)"
               R"(<text id="e">Hello &n;</text><g id="to"/></svg>)");

  RemoveAndInsert(document);

  EXPECT_THAT(ElementById(document, "e").cast<SVGTextElement>().textContent(), Eq("Hello World"));
  EXPECT_THAT(document.source(), testing::HasSubstr(">Hello World</text>"));
}

// The written text is next to the new element in the source.
TEST(SVGDocument, ElementAddedBehindWrittenTextCanBeEditedInTheSource) {
  for (const bool created : {false, true}) {
    SCOPED_TRACE(created ? "created" : "parsed");
    auto document =
        ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'>" +
                 std::string(created ? "" : "<text id='e'>a</text>") + "<g id='to'/></svg>");
    if (created) {
      SVGTextElement text = SVGTextElement::Create(document);
      text.setAttribute("id", "e");
      text.setTextContent("a");
      ElementById(document, "to").appendChild(text);
    } else {
      RemoveAndInsert(document);
    }
    SVGElement span = SVGTSpanElement::Create(document);
    span.setAttribute("x", "1");
    ElementById(document, "e").appendChild(span);
    ASSERT_THAT(document.source(), testing::HasSubstr("a<tspan x=\"1\"/></text>"));

    const std::size_t value = document.source().find("x=\"1\"") + 3;
    const auto result = document.applySourceEdit(xml::XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(value), FileOffset::Offset(value + 1)},
        .replacement = "2",
        .sourceVersion = document.sourceVersion()});

    EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
    EXPECT_THAT(span.getAttribute("x"), Optional(RcString("2")));
  }
}

TEST(SVGDocument, ChangedTextDoesNotBlockInsertionAtTheTreeNodeLimit) {
  auto document = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="to"/><text id="e">a</text></svg>)");
  document.registry().ctx().get<xml::components::XMLDocumentContext>().maximumSourceEditTreeNodes =
      3;
  SVGElement element = ElementById(document, "e");
  element.remove();
  element.cast<SVGTextElement>().setTextContent("b");

  ElementById(document, "to").appendChild(element);

  EXPECT_THAT(document.source(), testing::HasSubstr(R"(<text id="e"/></g>)"));
}

/// Every element below \p element, in document order.
std::vector<SVGElement> Descendants(const SVGElement& element) {
  std::vector<SVGElement> result;
  for (std::optional<SVGElement> child = element.firstChild(); child;
       child = child->nextSibling()) {
    result.push_back(*child);
    const std::vector<SVGElement> nested = Descendants(*child);
    result.insert(result.end(), nested.begin(), nested.end());
  }
  return result;
}

std::vector<std::string> DescribeElements(const std::vector<SVGElement>& elements) {
  std::vector<std::string> result;
  for (const SVGElement& element : elements) {
    result.push_back(DescribeElement(element));
  }
  return result;
}

/// Tag and source of every element of \p document, in document order.
std::vector<std::string> ElementSources(SVGDocument& document) {
  std::vector<std::string> result;
  for (const SVGElement& element : Descendants(document.svgElement())) {
    const std::optional<SourceRange> range =
        xml::XMLNode::TryCast(element.entityHandle()).value().getNodeLocation();
    result.push_back(
        element.tagName().toString() + " " +
        (range ? std::string(document.source().substr(
                     range->start.offset.value(), range->end.offset.value() - *range->start.offset))
               : "without a range"));
  }
  return result;
}

/// Content of `#e`, a `<g>` that is moved or renamed without a change of this content.
class SVGDocumentUnchangedContentTest : public testing::TestWithParam<std::string_view> {
protected:
  static void expectMatchesSource(SVGDocument& document) {
    SVGDocument parsed = ParseSVG(document.source());
    EXPECT_THAT(ElementSources(document), Eq(ElementSources(parsed)));
  }

  static std::string source(std::string_view content) {
    return "<svg xmlns='http://www.w3.org/2000/svg'><g id='to'></g>\n<g id='e'>" +
           std::string(content) + "</g></svg>";
  }
};

TEST_P(SVGDocumentUnchangedContentTest, MoveKeepsElementsAndCanBeUndone) {
  SVGDocument document = ParseSVG(source(GetParam()));
  SVGElement moved = ElementById(document, "e");
  const std::vector<std::string> elements = DescribeElements(Descendants(moved));
  SVGElement rect = document.querySelector("rect").value();

  ElementById(document, "to").appendChild(moved);
  EXPECT_THAT(DescribeElements(Descendants(moved)), Eq(elements));
  expectMatchesSource(document);
  rect.setAttribute("x", "1");
  EXPECT_THAT(document.source(), testing::HasSubstr("<rect x=\"1\"/>"));

  document.svgElement().appendChild(moved);
  EXPECT_THAT(DescribeElements(Descendants(moved)), Eq(elements));
  expectMatchesSource(document);
  rect.setAttribute("x", "2");
  EXPECT_THAT(document.source(), testing::HasSubstr("<rect x=\"2\"/>"));
  expectMatchesSource(document);
}

TEST_P(SVGDocumentUnchangedContentTest, RenameKeepsElements) {
  SVGDocument document = ParseSVG(source(GetParam()));
  const std::vector<std::string> elements =
      DescribeElements(Descendants(ElementById(document, "e")));
  SVGElement rect = document.querySelector("rect").value();
  const auto replace = [&document](std::size_t offset) {
    return document.applySourceEdit(xml::XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + 1)},
        .replacement = "a",
        .sourceVersion = document.sourceVersion(),
    });
  };

  // The closing tag alone does not parse, so only the second edit renames the element.
  (void)replace(document.source().rfind("</g>") + 2);
  EXPECT_THAT(replace(document.source().find("g id='e'")).diagnostic, Eq(std::nullopt));

  EXPECT_THAT(ElementById(document, "e").type(), Eq(ElementType::A));
  EXPECT_THAT(DescribeElements(Descendants(ElementById(document, "e"))), Eq(elements));
  expectMatchesSource(document);
  rect.setAttribute("x", "1");
  EXPECT_THAT(document.source(), testing::HasSubstr("<rect x=\"1\"/>"));
  expectMatchesSource(document);
}

INSTANTIATE_TEST_SUITE_P(
    Contents, SVGDocumentUnchangedContentTest,
    testing::Values("<rect/>", " <rect/> ", "\n  <circle/>\n  <rect/>\n", "<rect/><text>a</text>",
                    "<text>a<tspan>b</tspan>c</text><rect/>", " <g> <g> <rect/> </g> </g> <g/> ",
                    "<!--c--><rect/><rect/>", "<g><title>t</title> <rect/></g>",
                    "<style>rect { fill: red }</style> <rect/>",
                    " <linearGradient> <stop/> <stop/> </linearGradient> <rect/>",
                    " <circle id='c'/> <rect/> <use href='#c'/> "));

// Typed setters change only the document (#3279). An element that a move keeps also keeps values
// that take precedence over its attributes. Others go back to the attribute.
TEST(SVGDocument, MoveTreatsTypedValuesTheSameWithAndWithoutId) {
  for (const std::string_view id : {" id='i'", ""}) {
    SCOPED_TRACE(id);
    auto document =
        ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><g id='to'/><g id='e'> <image" +
                 std::string(id) + " width='1' preserveAspectRatio='none'/> </g></svg>");
    SVGImageElement image = document.querySelector("image")->cast<SVGImageElement>();
    image.setWidth(Lengthd(5));
    image.setHeight(Lengthd(7));
    image.setPreserveAspectRatio(PreserveAspectRatio::Default());

    ElementById(document, "to").appendChild(ElementById(document, "e"));

    EXPECT_THAT(document.querySelector("image"), Optional(IsElement(image)));
    EXPECT_THAT(image.width(), Optional(Lengthd(5)));
    EXPECT_THAT(image.height(), Optional(Lengthd(7)));
    EXPECT_THAT(image.preserveAspectRatio(), Eq(PreserveAspectRatio::None()));
    EXPECT_THAT(document.source(), testing::HasSubstr("width='1' preserveAspectRatio='none'/>"));
  }
}

// The nodes that an edit removes only count while something still refers to them.
TEST(SVGDocument, ReplacedElementsDoNotCountForTheTreeNodeLimit) {
  constexpr std::string_view kRects = "<g><rect/><rect/></g><rect/>";
  constexpr std::string_view kPaths = "<g><path/><path/></g><path/>";
  parser::SVGParser::Options options;
  options.maximumTreeNodes = 7;
  auto document = ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'><g id='e'>" +
                               std::string(kRects) + "</g><text id='t'/></svg>",
                           options);
  const SVGElement parent = ElementById(document, "e");
  const SVGElement other = ElementById(document, "t");

  for (int i = 0; i < 3; ++i) {
    SCOPED_TRACE(i);
    EXPECT_THAT(ReplaceInSource(document, kRects, kPaths), WasApplied());
    EXPECT_THAT(document.querySelector("rect"), Eq(std::nullopt));
    EXPECT_THAT(document.querySelector("path"), testing::Ne(std::nullopt));
    EXPECT_THAT(ReplaceInSource(document, kPaths, kRects), WasApplied());
    EXPECT_THAT(document.querySelector("path"), Eq(std::nullopt));
  }

  EXPECT_THAT(document.querySelector("#e"), Optional(IsElement(parent)));
  EXPECT_THAT(document.querySelector("#t"), Optional(IsElement(other)));
  EXPECT_THAT(document.xmlDocument().remainingSourceEditTreeNodeBudget(), Eq(0u));
}

TEST(SVGDocument, ReplacedElementsWithAHandleCountForTheTreeNodeLimit) {
  parser::SVGParser::Options options;
  options.maximumTreeNodes = 6;
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><g id='e'><g><rect id='r'/><rect/></g></g></svg>",
      options);
  const std::string source(document.source());
  constexpr std::string_view kOld = "<g><rect id='r'/><rect/></g>";
  constexpr std::string_view kNew = "<path/><path/>";

  {
    // The handle keeps the whole removed subtree: 5 nodes and 2 new ones do not fit.
    const SVGElement held = ElementById(document, "r");
    const xml::ApplySourceEditResult refused = ReplaceInSource(document, kOld, kNew);
    EXPECT_FALSE(refused.applied);
    ASSERT_THAT(refused.diagnostic, testing::Ne(std::nullopt));
    EXPECT_THAT(refused.diagnostic->reason, testing::HasSubstr("tree-node limit"));
    EXPECT_FALSE(refused.limitExceeded) << "The result fits";
    EXPECT_THAT(document.source(), Eq(source));
    EXPECT_THAT(document.querySelector("#r"), Optional(IsElement(held)));

    // Without the held nodes this result does not fit either.
    const xml::ApplySourceEditResult tooMany =
        ReplaceInSource(document, kOld, "<path/><path/><path/><path/><path/>");
    EXPECT_FALSE(tooMany.applied);
    EXPECT_TRUE(tooMany.limitExceeded);
  }

  EXPECT_THAT(ReplaceInSource(document, kOld, kNew), WasApplied());
  EXPECT_THAT(document.querySelector("rect"), Eq(std::nullopt));
  EXPECT_THAT(document.xmlDocument().remainingSourceEditTreeNodeBudget(), Eq(2u));
}

TEST(SVGDocument, ReplacedElementsDoNotCountForTheAttributeLimit) {
  xml::XMLParser::Options options;
  options.maxTotalAttributes = 4;
  ParseWarningSink sink = ParseWarningSink::Disabled();
  auto parsed = xml::XMLParser::Parse(
      "<svg xmlns='http://www.w3.org/2000/svg'><g id='e'><rect x='1' y='2'/></g></svg>", options);
  ASSERT_THAT(parsed, NoParseError());
  auto maybeDocument = parser::SVGParser::ParseXMLDocument(std::move(parsed.result()), sink);
  ASSERT_THAT(maybeDocument, NoParseError());
  SVGDocument document = std::move(maybeDocument.result());

  EXPECT_THAT(ReplaceInSource(document, "<rect x='1' y='2'/>", "<path d='M0 0' fill='red'/>"),
              WasApplied());
  EXPECT_THAT(document.querySelector("path"), testing::Ne(std::nullopt));

  const std::string source(document.source());
  const xml::ApplySourceEditResult refused =
      ReplaceInSource(document, "<path d='M0 0' fill='red'/>", "<rect x='1' y='2' width='3'/>");
  EXPECT_FALSE(refused.applied);
  EXPECT_TRUE(refused.limitExceeded);
  EXPECT_THAT(document.source(), Eq(source));
}

// A rename replaces the element. The old one goes unless a handle holds it.
TEST(SVGDocument, RenamedElementDoesNotCountForTheTreeNodeLimit) {
  for (const bool held : {false, true}) {
    SCOPED_TRACE(held);
    parser::SVGParser::Options options;
    options.maximumTreeNodes = 3;
    auto document = ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg'><rect id='r'/><circle id='c'/></svg>", options);
    const SVGElement other = ElementById(document, "c");
    std::optional<SVGElement> handle;
    if (held) {
      handle = ElementById(document, "r");
    }

    const xml::ApplySourceEditResult result = ReplaceInSource(document, "<rect", "<path");

    EXPECT_THAT(result.applied, Eq(!held));
    EXPECT_THAT(result.diagnostic.has_value(), Eq(held));
    EXPECT_FALSE(result.limitExceeded) << "The result has as many nodes as before";
    EXPECT_THAT(ElementById(document, "r").tagName(),
                Eq(xml::XMLQualifiedNameRef(held ? "rect" : "path")));
    EXPECT_THAT(document.querySelector("#c"), Optional(IsElement(other)));
  }
}

/// Replace the bytes from \p start to \p end of the text of `#e`, which has no other content.
xml::ApplySourceEditResult ReplaceSpan(SVGDocument& document, std::size_t start, std::size_t end,
                                       std::string_view replacement) {
  const std::array edits{xml::XMLTextSpanEdit{.childIndex = std::nullopt,
                                              .startOffset = start,
                                              .endOffset = end,
                                              .replacement = std::string(replacement)}};
  return document.replaceElementTextSpans(ElementById(document, "e"), edits);
}

/// An edit of a document with `<text id='e'>old</text><g id='to'/>`.
struct RevisionCase {
  std::string_view name;                   ///< Name for failure messages.
  std::function<void(SVGDocument&)> edit;  ///< Edits the document.
  std::uint64_t revisions;                 ///< Expected number of new revisions.
  std::string_view expectedText = "old";   ///< Expected text of `#e` after the edit.
};

/// Expect each of \p cases to raise the revision as often as it says, on a document that
/// \p prepare changed first.
void ExpectRevisions(const std::vector<RevisionCase>& cases,
                     const std::function<void(SVGDocument&)>& prepare) {
  for (const RevisionCase& test : cases) {
    SCOPED_TRACE(test.name);
    auto document = ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg'><text id='e'>old</text><g id='to'/></svg>");
    prepare(document);
    const std::uint64_t revision = document.handle()->revision();
    test.edit(document);
    EXPECT_THAT(document.handle()->revision(), testing::Eq(revision + test.revisions));
    EXPECT_THAT(ElementById(document, "e").textContent(), testing::Eq(test.expectedText));
  }
}

/// Edits of the text of `#e` through the source.
std::vector<RevisionCase> TextEditCases() {
  return {
      {"source",
       [](SVGDocument& document) {
         EXPECT_THAT(ReplaceInSource(document, "old", "new"), WasApplied());
       },
       1, "new"},
      {"span",
       [](SVGDocument& document) { EXPECT_THAT(ReplaceSpan(document, 0, 1, "x"), WasApplied()); },
       1, "xld"},
      {"two spans",
       [](SVGDocument& document) {
         const std::array edits{
             xml::XMLTextSpanEdit{
                 .childIndex = std::nullopt, .startOffset = 0, .endOffset = 1, .replacement = "x"},
             xml::XMLTextSpanEdit{
                 .childIndex = std::nullopt, .startOffset = 2, .endOffset = 3, .replacement = "yz"},
         };
         EXPECT_THAT(document.replaceElementTextSpans(ElementById(document, "e"), edits),
                     WasApplied());
       },
       1, "xlyz"},
      {"same source",
       [](SVGDocument& document) {
         EXPECT_THAT(ReplaceInSource(document, "old", "old"), WasApplied());
       },
       0},
      {"same span",
       [](SVGDocument& document) { EXPECT_THAT(ReplaceSpan(document, 0, 1, "o"), WasApplied()); },
       0},
      {"empty span",
       [](SVGDocument& document) { EXPECT_THAT(ReplaceSpan(document, 1, 1, ""), WasApplied()); },
       0},
      {"refused source version",
       [](SVGDocument& document) {
         const std::string source(document.source());
         const std::size_t start = source.find("old");
         EXPECT_THAT(
             document.applySourceEdit(xml::XMLEditIntent{
                 .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + 3)},
                 .replacement = "new",
                 .sourceVersion = document.sourceVersion() + 1,
             }),
             testing::Not(WasApplied()));
         EXPECT_THAT(document.source(), testing::Eq(source));
       },
       0},
      {"refused span",
       [](SVGDocument& document) {
         const std::string source(document.source());
         EXPECT_THAT(ReplaceSpan(document, 0, 100, "x"), testing::Not(WasApplied()));
         EXPECT_THAT(document.source(), testing::Eq(source));
       },
       0},
  };
}

TEST(SVGDocument, TextEditsRaiseTheRevisionOnce) {
  ExpectRevisions(TextEditCases(), [](SVGDocument&) {});
}

// The text is a node of its own after the element was read again, and writing it raises the
// revision too.
TEST(SVGDocument, TextNodeEditsRaiseTheRevisionOnce) {
  ExpectRevisions(TextEditCases(), [](SVGDocument& document) {
    ASSERT_THAT(ReplaceInSource(document, "</text>", "</text><g/>"), WasApplied());
    ASSERT_THAT(XmlElement(document).firstChild(), testing::Ne(std::nullopt));
  });
}

TEST(SVGDocument, OtherSourceEditsRaiseTheRevisionOnce) {
  const std::vector<RevisionCase> cases = {
      {"attribute in the source",
       [](SVGDocument& document) {
         EXPECT_THAT(ReplaceInSource(document, "<g id='to'", "<g id='to' fill='red'"),
                     WasApplied());
       },
       1},
      {"element in the source",
       [](SVGDocument& document) {
         EXPECT_THAT(ReplaceInSource(document, "<g id='to'/>", "<g id='to'><g/></g>"),
                     WasApplied());
       },
       1},
      // The source changes although the text cannot be read again.
      {"source that does not parse",
       [](SVGDocument& document) {
         const xml::ApplySourceEditResult result = ReplaceInSource(document, "old", "one<tspan");
         EXPECT_THAT(result, WasApplied());
         EXPECT_THAT(result.diagnostic, testing::Ne(std::nullopt));
         EXPECT_THAT(document.source(), testing::HasSubstr("one<tspan"));
       },
       1},
  };
  ExpectRevisions(cases, [](SVGDocument&) {});
}

// Appended text is not in the source, so reading the same source again removes it.
TEST(SVGDocument, SameSourceRaisesTheRevisionIfItRemovesAppendedText) {
  const std::vector<RevisionCase> cases = {
      {"source",
       [](SVGDocument& document) {
         EXPECT_THAT(ReplaceInSource(document, "old", "old"), WasApplied());
       },
       1},
      {"span",
       [](SVGDocument& document) { EXPECT_THAT(ReplaceSpan(document, 0, 1, "o"), WasApplied()); },
       1},
  };
  for (const bool textNode : {false, true}) {
    SCOPED_TRACE(textNode ? "text node" : "text of the element");
    ExpectRevisions(cases, [textNode](SVGDocument& document) {
      if (textNode) {
        ASSERT_THAT(ReplaceInSource(document, "</text>", "</text><g/>"), WasApplied());
      }
      ElementById(document, "e").cast<SVGTextElement>().appendText("!");
      ASSERT_THAT(ElementById(document, "e").textContent(), testing::Eq("old!"));
    });
  }
}

}  // namespace donner::svg
