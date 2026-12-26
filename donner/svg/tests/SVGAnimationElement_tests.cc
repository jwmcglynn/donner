#include "donner/svg/SVGAnimationElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/DomError.h"
#include "donner/base/Expected.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/SVGAnimateElement.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGMPathElement.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/parser/SVGParser.h"

using testing::ElementsAre;
using testing::ElementsAreArray;
using testing::Eq;
using testing::Ne;
using testing::Optional;
using testing::StrEq;

namespace donner::svg {
namespace {

/// Parses \p content as the children of an `<svg>` element.
SVGDocument ParseContent(std::string_view content,
                         ProcessingMode mode = ProcessingMode::DynamicInteractive) {
  ParseWarningSink warnings;
  SVGDocument::Settings settings;
  settings.processingMode = mode;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">)" +
          std::string(content) + "</svg>",
      warnings, {}, std::move(settings));
  EXPECT_THAT(parsed, NoParseError());
  return std::move(parsed.result());
}

SVGAnimationElement AnimationById(SVGDocument& document, std::string_view selector) {
  return document.querySelector(selector).value().cast<SVGAnimationElement>();
}

/// Parses a `<set id="a">` on a rect with the given timing attributes.
SVGDocument ParseTiming(std::string_view timing) {
  return ParseContent(R"(<rect><set id="a" attributeName="fill" to="red" )" + std::string(timing) +
                      "/></rect>");
}

std::optional<std::string> TargetId(const SVGAnimationElement& animation) {
  const std::optional<SVGElement> target = animation.targetElement();
  return target ? std::optional<std::string>(target->id().str()) : std::nullopt;
}

/// The `transform` that motion animations apply to `#r` one second into the document.
std::optional<std::string> MotionAtOneSecond(SVGDocument& document) {
  components::AnimationSystem().advance(document.registry(), 1.0);
  const Entity target = document.querySelector("#r").value().entityHandle().entity();
  const auto* values = document.registry().try_get<components::AnimatedValuesComponent>(target);
  if (values == nullptr || !values->overrides.contains("transform")) {
    return std::nullopt;
  }
  return values->overrides.at("transform");
}

}  // namespace

/// @test The four timed animation elements cast to the base class, and `<mpath>` does not.
TEST(SVGAnimationElementTests, IsBaseOfTimedAnimationElements) {
  auto document = ParseContent(R"(
    <rect id="r">
      <animate/><set/><animateTransform/>
      <animateMotion><mpath id="path"/></animateMotion>
    </rect>)");
  for (const std::string_view selector : {"animate", "set", "animateTransform", "animateMotion"}) {
    SCOPED_TRACE(selector);
    EXPECT_THAT(document.querySelector(selector)->tryCast<SVGAnimationElement>(), Ne(std::nullopt));
  }
  EXPECT_THAT(document.querySelector("#path")->tryCast<SVGAnimationElement>(), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#r")->tryCast<SVGAnimationElement>(), Eq(std::nullopt));
}

/// @test The target is the `href` element, then the `xlink:href` element, then the parent.
TEST(SVGAnimationElementTests, TargetElementIsReferenceOrParent) {
  auto document = ParseContent(R"(
    <rect id="other"/><rect id="legacy"/>
    <rect id="parent">
      <animate id="byParent"/>
      <set id="byHref" href="#other"/>
      <animateTransform id="byXlink" xlink:href="#legacy"/>
      <animateMotion id="byBoth" href="#other" xlink:href="#legacy"/>
      <set id="missing" href="#nothing"/>
      <set id="empty" href=""/>
    </rect>)");
  EXPECT_THAT(TargetId(AnimationById(document, "#byParent")), Optional(StrEq("parent")));
  EXPECT_THAT(TargetId(AnimationById(document, "#byHref")), Optional(StrEq("other")));
  EXPECT_THAT(TargetId(AnimationById(document, "#byXlink")), Optional(StrEq("legacy")));
  EXPECT_THAT(TargetId(AnimationById(document, "#byBoth")), Optional(StrEq("other")));
  EXPECT_THAT(TargetId(AnimationById(document, "#missing")), Eq(std::nullopt));
  EXPECT_THAT(TargetId(AnimationById(document, "#empty")), Eq(std::nullopt));
}

/// @test The target is the element that the `href` names by a fragment of the same document. Any
/// other value has no target, not even the parent.
TEST(SVGAnimationElementTests, TargetElementIsNamedByAFragment) {
  const std::vector<std::pair<std::string_view, std::optional<std::string>>> cases = {
      {"#b", "b"},
      {" #b ", "b"},
      {"#%62", "b"},
      {"#a%20b", "a b"},
      {"b", std::nullopt},
      {"%62", std::nullopt},
      {"other.svg", std::nullopt},
      {"other.svg#b", std::nullopt},
      {"#", std::nullopt},
      {" ", std::nullopt},
      {"", std::nullopt},
      {"#missing", std::nullopt},
  };
  for (const std::string_view element : {"animate", "set", "animateTransform", "animateMotion"}) {
    for (const std::string_view attribute : {"href", "xlink:href"}) {
      for (const auto& [href, target] : cases) {
        SCOPED_TRACE(testing::Message() << element << " " << attribute << "=\"" << href << "\"");
        auto document =
            ParseContent(R"(<rect id="b"/><rect id="a b"/><rect id="parent"><)" +
                         std::string(element) + R"( id="animation" )" + std::string(attribute) +
                         "=\"" + std::string(href) + "\"/></rect>");
        EXPECT_THAT(TargetId(AnimationById(document, "#animation")), Eq(target));
      }
    }
  }
}

/// @test The target follows edits to the attribute and the tree.
TEST(SVGAnimationElementTests, TargetElementFollowsMutations) {
  auto document = ParseContent(R"(
    <rect id="other"/><rect id="parent"><set id="a" attributeName="fill" to="red"/></rect>)");
  SVGAnimationElement animation = AnimationById(document, "#a");

  animation.setAttribute("href", "#other");
  EXPECT_THAT(TargetId(animation), Optional(StrEq("other")));
  document.querySelector("#other")->remove();
  EXPECT_THAT(TargetId(animation), Eq(std::nullopt));
  animation.removeAttribute("href");
  EXPECT_THAT(TargetId(animation), Optional(StrEq("parent")));
  document.querySelector("#parent")->remove();
  EXPECT_THAT(TargetId(animation), Eq(std::nullopt));
}

/// @test Only the element that `href` names has an animated value, also after an edit, and an
/// element that gets the id later is found.
TEST(SVGAnimationElementTests, AnimatedValueFollowsHref) {
  auto document = ParseContent(R"(
    <rect id="b"/><rect class="later"/>
    <rect id="parent"><set id="a" href="b" attributeName="fill" to="red"/></rect>)");
  const auto animated = [&document] {
    components::AnimationSystem().advance(document.registry(), 1.0);
    std::vector<std::string> result;
    for (const std::string selector : {"#b", ".later", "#parent"}) {
      const Entity entity = document.querySelector(selector).value().entityHandle().entity();
      const auto* values = document.registry().try_get<components::AnimatedValuesComponent>(entity);
      if (values != nullptr &&
          (values->overrides.contains("fill") || values->contextualLengths.contains("fill"))) {
        result.push_back(selector);
      }
    }
    return result;
  };
  SVGAnimationElement animation = AnimationById(document, "#a");

  EXPECT_THAT(animated(), testing::IsEmpty());
  animation.setAttribute("href", "#b");
  EXPECT_THAT(animated(), ElementsAre("#b"));
  animation.setAttribute("href", "b");
  EXPECT_THAT(animated(), testing::IsEmpty());

  animation.setAttribute("href", "#c");
  EXPECT_THAT(animated(), testing::IsEmpty());
  document.querySelector(".later")->setAttribute("id", "c");
  EXPECT_THAT(animated(), ElementsAre(".later"));
}

/// @test The start time is that of the active interval, or else of the next one, at any time.
TEST(SVGAnimationElementTests, GetStartTimeReportsCurrentInterval) {
  struct Case {
    std::string_view timing;
    /// Document times, in the order they are set, with the expected start time at each.
    std::vector<std::pair<double, std::optional<double>>> samples;
  };
  const std::vector<Case> cases = {
      {R"(dur="1s")", {{0, 0}, {0.5, 0}, {1, std::nullopt}}},
      {R"(begin="2s" dur="3s")",
       {{0, 2}, {2, 2}, {4.5, 2}, {5, std::nullopt}, {9, std::nullopt}, {1, 2}}},
      {R"(begin="2s" dur="3s" fill="freeze")", {{4.5, 2}, {5, std::nullopt}}},
      {R"(begin="1s; 3s" dur="1s")",
       {{0, 1}, {1, 1}, {1.5, 1}, {2, 3}, {3, 3}, {4, std::nullopt}, {1.5, 1}}},
      {R"(begin="1s" dur="1s" repeatCount="3")", {{0, 1}, {3.5, 1}, {4, std::nullopt}}},
      {R"(begin="1s" dur="1s" repeatCount="indefinite")", {{0, 1}, {1000, 1}}},
      {R"(begin="1s" dur="indefinite")", {{0, 1}, {1000, 1}}},
      {R"(begin="1s")", {{0, 1}, {1000, 1}}},
      {R"(begin="1s" dur="10s" end="4s")", {{3.5, 1}, {4, std::nullopt}}},
      {R"(begin="5s" dur="4s" end="2s")",
       {{0, std::nullopt}, {5, std::nullopt}, {6, std::nullopt}}},
      {R"(begin="0s; 3s" dur="5s")", {{1, 0}, {3, 3}, {7.5, 3}, {8, std::nullopt}}},
      {R"(begin="0s; 3s; 6s" dur="5s" restart="whenNotActive")",
       {{3, 0}, {5, 6}, {11, std::nullopt}}},
      {R"(begin="0s; 6s" dur="5s" restart="never")", {{3, 0}, {5, std::nullopt}}},
      {R"(begin="-1s" dur="3s")", {{0, -1}, {1.5, -1}, {2, std::nullopt}}},
      {R"(begin="-5s" dur="2s")", {{0, std::nullopt}}},
      {R"(begin="indefinite" dur="1s")", {{0, std::nullopt}, {5, std::nullopt}}},
      {R"(begin="missing.begin" dur="1s")", {{0, std::nullopt}}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.timing);
    auto document = ParseTiming(test.timing);
    const SVGAnimationElement animation = AnimationById(document, "#a");
    std::vector<std::pair<double, std::optional<double>>> actual;
    for (const auto& [time, expected] : test.samples) {
      document.setTime(time);
      const Expected<double, DomError> start = animation.getStartTime();
      actual.emplace_back(animation.getCurrentTime(), start ? std::optional(*start) : std::nullopt);
    }
    EXPECT_THAT(actual, ElementsAreArray(test.samples));
  }
}

/// @test Start times that depend on another animation or on an event resolve like rendering does.
TEST(SVGAnimationElementTests, GetStartTimeResolvesSyncbaseAndEventTimes) {
  auto document = ParseContent(R"(
    <rect id="r">
      <set id="first" attributeName="fill" to="red" begin="r.click" dur="2s"/>
      <set id="second" attributeName="fill" to="blue" begin="first.end+1s" dur="2s"/>
    </rect>)");
  const SVGAnimationElement first = AnimationById(document, "#first");
  const SVGAnimationElement second = AnimationById(document, "#second");
  EXPECT_THAT(first.getStartTime(), IsDomError(DomErrorType::InvalidStateError));
  EXPECT_THAT(second.getStartTime(), IsDomError(DomErrorType::InvalidStateError));

  document.setTime(4);
  ASSERT_THAT(document.dispatchAnimationEvent("click", *document.querySelector("#r")), Eq(true));
  EXPECT_THAT(first.getStartTime(), Optional(4.0));
  EXPECT_THAT(second.getStartTime(), Optional(7.0));
}

/// @test Timing queries reflect attribute edits without a render in between.
TEST(SVGAnimationElementTests, TimingFollowsAttributeEdits) {
  auto document = ParseTiming(R"(begin="2s" dur="3s")");
  SVGAnimationElement animation = AnimationById(document, "#a");
  EXPECT_THAT(animation.getStartTime(), Optional(2.0));
  EXPECT_THAT(animation.getSimpleDuration(), Optional(3.0));

  animation.setAttribute("begin", "4s");
  animation.setAttribute("dur", "500ms");
  EXPECT_THAT(animation.getStartTime(), Optional(4.0));
  EXPECT_THAT(animation.getSimpleDuration(), Optional(0.5));

  animation.removeAttribute("begin");
  animation.removeAttribute("dur");
  EXPECT_THAT(animation.getStartTime(), Optional(0.0));
  EXPECT_THAT(animation.getSimpleDuration(), IsDomError(DomErrorType::NotSupportedError));
}

/// @test An element outside the document has no current interval but keeps its simple duration.
TEST(SVGAnimationElementTests, DetachedElementHasNoInterval) {
  auto document = ParseTiming(R"(dur="3s")");
  SVGAnimationElement animation = AnimationById(document, "#a");
  animation.remove();
  EXPECT_THAT(animation.getStartTime(), IsDomError(DomErrorType::InvalidStateError));
  EXPECT_THAT(animation.getSimpleDuration(), Optional(3.0));
  EXPECT_THAT(animation.beginElement(), Eq(false));

  SVGAnimateElement created = SVGAnimateElement::Create(document);
  EXPECT_THAT(created.targetElement(), Eq(std::nullopt));
  EXPECT_THAT(created.getStartTime(), IsDomError(DomErrorType::InvalidStateError));
  EXPECT_THAT(created.getSimpleDuration(), IsDomError(DomErrorType::NotSupportedError));
  created.setAttribute("dur", "2s");
  EXPECT_THAT(created.getSimpleDuration(), Optional(2.0));
}

/// @test Reading the timing does not change what a later begin, end or sample does.
TEST(SVGAnimationElementTests, QueriesDoNotDisturbTimeline) {
  const auto run = [](bool query) {
    auto document = ParseContent(R"(
      <rect id="r"><animateMotion id="a" path="M0 0H100" begin="indefinite" dur="2s"/></rect>)");
    SVGAnimationElement animation = AnimationById(document, "#a");
    const auto maybeQuery = [&] {
      if (query) {
        (void)animation.targetElement();
        (void)animation.getStartTime();
        (void)animation.getSimpleDuration();
      }
    };
    std::vector<std::optional<std::string>> samples;
    maybeQuery();
    animation.beginElementAt(0.5);
    maybeQuery();
    samples.push_back(MotionAtOneSecond(document));
    document.setTime(1.5);
    maybeQuery();
    animation.endElement();
    maybeQuery();
    samples.push_back(MotionAtOneSecond(document));
    for (const SVGAnimationEvent& event : document.animationEvents(0, 10).events) {
      samples.push_back(std::to_string(event.time));
    }
    return samples;
  };
  const auto expected = run(false);
  EXPECT_THAT(expected,
              ElementsAre(Optional(StrEq("translate(25, 0)")), Optional(StrEq("translate(25, 0)")),
                          Optional(StrEq("0.500000")), Optional(StrEq("1.500000"))));
  EXPECT_THAT(run(true), Eq(expected));
}

/// @test The queries work while the document allows concurrent access.
TEST(SVGAnimationElementTests, QueriesInConcurrentDom) {
  auto document = ParseTiming(R"(begin="2s" dur="3s")");
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  const SVGAnimationElement animation = AnimationById(document, "#a");
  document.setTime(1);
  EXPECT_THAT(animation.targetElement(), Ne(std::nullopt));
  EXPECT_THAT(animation.getCurrentTime(), Eq(1.0));
  EXPECT_THAT(animation.getStartTime(), Optional(2.0));
  EXPECT_THAT(animation.getSimpleDuration(), Optional(3.0));
}

/// @test The queries work inside a read scope the caller already holds.
TEST(SVGAnimationElementTests, QueriesInsideReadScope) {
  for (const ThreadingMode mode : {ThreadingMode::SingleThreaded, ThreadingMode::ConcurrentDom}) {
    SCOPED_TRACE(testing::Message() << "mode " << static_cast<int>(mode));
    auto document = ParseTiming(R"(begin="2s" dur="3s")");
    document.setThreadingMode(mode);
    const SVGAnimationElement animation = AnimationById(document, "#a");
    document.setTime(1);
    animation.withReadAccess([&](DocumentReadAccess&, EntityHandle) {
      EXPECT_THAT(animation.targetElement(), Ne(std::nullopt));
      EXPECT_THAT(animation.getCurrentTime(), Eq(1.0));
      EXPECT_THAT(animation.getStartTime(), Optional(2.0));
      EXPECT_THAT(animation.getSimpleDuration(), Optional(3.0));
    });
    // The scope gave its access back, so a write still succeeds.
    document.setTime(6);
    EXPECT_THAT(animation.getStartTime(), IsDomError(DomErrorType::InvalidStateError));
  }
}

/// @test Documents with more animations than the limit do not animate, so have no intervals.
TEST(SVGAnimationElementTests, TooManyAnimationsHaveNoInterval) {
  std::string content = R"(<rect><set id="a" dur="3s"/>)";
  for (int i = 0; i < 4096; ++i) {
    content += "<set/>";
  }
  auto document = ParseContent(content + "</rect>");
  const SVGAnimationElement animation = AnimationById(document, "#a");
  EXPECT_THAT(animation.getStartTime(), IsDomError(DomErrorType::InvalidStateError));
  EXPECT_THAT(animation.getSimpleDuration(), Optional(3.0));
}

/// @test Elements outside the SVG namespace are not animated, so are not targets.
TEST(SVGAnimationElementTests, TargetElementMustBeSvg) {
  auto document = ParseContent(R"(
    <foreign id="foreign" xmlns="urn:example">
      <set xmlns="http://www.w3.org/2000/svg" id="child"/>
    </foreign>
    <rect><set id="reference" href="#foreign"/></rect>)");
  EXPECT_THAT(TargetId(AnimationById(document, "#child")), Eq(std::nullopt));
  EXPECT_THAT(TargetId(AnimationById(document, "#reference")), Eq(std::nullopt));
}

/// @test Secure static documents do not animate, and secure animated ones only run authored times.
TEST(SVGAnimationElementTests, ProcessingModes) {
  constexpr std::string_view kContent =
      R"(<rect><set id="a" attributeName="fill" to="red" begin="2s" dur="3s"/></rect>)";
  auto secureStatic = ParseContent(kContent, ProcessingMode::SecureStatic);
  SVGAnimationElement staticAnimation = AnimationById(secureStatic, "#a");
  EXPECT_THAT(staticAnimation.getStartTime(), IsDomError(DomErrorType::InvalidStateError));
  EXPECT_THAT(staticAnimation.beginElement(), Eq(false));

  auto secureAnimated = ParseContent(kContent, ProcessingMode::SecureAnimated);
  SVGAnimationElement animation = AnimationById(secureAnimated, "#a");
  EXPECT_THAT(animation.getStartTime(), Optional(2.0));
  EXPECT_THAT(animation.beginElement(), Eq(false));
  EXPECT_THAT(animation.getStartTime(), Optional(2.0));
}

/// @test The simple duration is `dur` alone, and is undefined unless it is a positive clock value.
TEST(SVGAnimationElementTests, GetSimpleDuration) {
  const std::vector<std::pair<std::string_view, std::optional<double>>> cases = {
      {R"(dur="3s")", 3},
      {R"(dur="00:01:30.5")", 90.5},
      {R"(dur="3s" repeatCount="4")", 3},
      {R"(dur="3s" repeatCount="indefinite")", 3},
      {R"(dur="3s" repeatDur="1s")", 3},
      {R"(dur="3s" end="1s")", 3},
      {R"(dur="3s" min="5s")", 3},
      {R"(dur="3s" begin="indefinite")", 3},
      {"", std::nullopt},
      {R"(end="2s")", std::nullopt},
      {R"(dur="indefinite")", std::nullopt},
      {R"(dur="media")", std::nullopt},
      {R"(dur="0s")", std::nullopt},
      {R"(dur="-1s")", std::nullopt},
      {R"(dur="soon")", std::nullopt},
  };
  for (const auto& [timing, expected] : cases) {
    SCOPED_TRACE(timing);
    auto document = ParseTiming(timing);
    const SVGAnimationElement animation = AnimationById(document, "#a");
    const testing::Matcher<Expected<double, DomError>> matchesExpected =
        expected ? testing::Matcher<Expected<double, DomError>>(HoldsValue(*expected))
                 : IsDomError(DomErrorType::NotSupportedError);
    EXPECT_THAT(animation.getSimpleDuration(), matchesExpected);
    document.setTime(100);
    EXPECT_THAT(animation.getSimpleDuration(), matchesExpected);
  }
}

/// @test Begin and end calls schedule instances relative to the document time.
TEST(SVGAnimationElementTests, BeginAndEndElement) {
  auto document = ParseTiming(R"(begin="indefinite" dur="10s")");
  SVGAnimationElement animation = AnimationById(document, "#a");
  EXPECT_THAT(animation.endElement(), Eq(false)) << "There is no active interval to end";

  document.setTime(2);
  EXPECT_THAT(animation.beginElement(), Eq(true));
  EXPECT_THAT(animation.getStartTime(), Optional(2.0));

  document.setTime(3);
  EXPECT_THAT(animation.endElementAt(1.5), Eq(true));
  EXPECT_THAT(animation.getStartTime(), Optional(2.0));
  document.setTime(4.5);
  EXPECT_THAT(animation.getStartTime(), IsDomError(DomErrorType::InvalidStateError));

  EXPECT_THAT(animation.beginElementAt(2), Eq(true));
  EXPECT_THAT(animation.getStartTime(), Optional(6.5));
  document.setTime(7);
  EXPECT_THAT(animation.endElement(), Eq(true));
  EXPECT_THAT(animation.getStartTime(), IsDomError(DomErrorType::InvalidStateError));

  EXPECT_THAT(animation.beginElementAt(std::numeric_limits<double>::quiet_NaN()), Eq(false));

  using Type = SVGAnimationEvent::Type;
  std::vector<std::pair<Type, double>> boundaries;
  for (const SVGAnimationEvent& event : document.animationEvents(0, 100).events) {
    boundaries.emplace_back(event.type, event.time);
  }
  EXPECT_THAT(boundaries, ElementsAre(std::pair(Type::Begin, 2.0), std::pair(Type::End, 4.5),
                                      std::pair(Type::Begin, 6.5), std::pair(Type::End, 7.0)));
}

/// @test `beginElement` is subject to `restart`.
TEST(SVGAnimationElementTests, BeginElementHonorsRestart) {
  for (const auto& [restart, expected] :
       {std::pair{"always", 1.0}, std::pair{"whenNotActive", 0.0}, std::pair{"never", 0.0}}) {
    SCOPED_TRACE(restart);
    auto document = ParseTiming(R"(dur="5s" restart=")" + std::string(restart) + "\"");
    SVGAnimationElement animation = AnimationById(document, "#a");
    document.setTime(1);
    animation.beginElement();
    EXPECT_THAT(animation.getStartTime(), Optional(expected));
  }
}

/// @test `href` reads the authored reference, preferring `href` over `xlink:href`.
TEST(SVGMPathElementTests, Href) {
  auto document = ParseContent(R"(
    <animateMotion>
      <mpath id="none"/><mpath id="plain" href="#a"/><mpath id="legacy" xlink:href="#b"/>
      <mpath id="both" href="#a" xlink:href="#b"/><mpath id="empty" href="" xlink:href="#b"/>
    </animateMotion>)");
  const auto href = [&](std::string_view selector) {
    return document.querySelector(selector).value().cast<SVGMPathElement>().href();
  };
  EXPECT_THAT(href("#none"), Eq(std::nullopt));
  EXPECT_THAT(href("#plain"), Optional(Eq("#a")));
  EXPECT_THAT(href("#legacy"), Optional(Eq("#b")));
  EXPECT_THAT(href("#both"), Optional(Eq("#a")));
  EXPECT_THAT(href("#empty"), Optional(Eq("")));
}

/// @test `setHref` updates the attribute and the path the motion follows.
TEST(SVGMPathElementTests, SetHref) {
  auto document = ParseContent(R"(
    <path id="down" d="M0 0V100"/><path id="right" d="M0 0H100"/>
    <rect id="r"><animateMotion dur="2s">
      <mpath id="reference" xlink:href="#right"/>
    </animateMotion></rect>)");
  SVGMPathElement reference = document.querySelector("#reference").value().cast<SVGMPathElement>();
  EXPECT_THAT(MotionAtOneSecond(document), Optional(StrEq("translate(50, 0)")));

  reference.setHref("#down");
  EXPECT_THAT(reference.href(), Optional(Eq("#down")));
  EXPECT_THAT(reference.getAttribute("href"), Optional(Eq("#down")));
  EXPECT_THAT(MotionAtOneSecond(document), Optional(StrEq("translate(0, 50)")));

  reference.setHref(std::nullopt);
  EXPECT_THAT(reference.getAttribute("href"), Eq(std::nullopt));
  EXPECT_THAT(reference.href(), Optional(Eq("#right")));
  EXPECT_THAT(MotionAtOneSecond(document), Optional(StrEq("translate(50, 0)")));
}

}  // namespace donner::svg
