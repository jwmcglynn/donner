#include "donner/svg/SVGAnimationElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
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
using testing::IsSupersetOf;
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

/// One end of an interval.
struct Boundary {
  SVGAnimationEvent::Type type;
  double time;

  bool operator==(const Boundary&) const = default;

  friend void PrintTo(const Boundary& boundary, std::ostream* os) {
    *os << (boundary.type == SVGAnimationEvent::Type::Begin ? "Begin(" : "End(") << boundary.time
        << ")";
  }
};

Boundary Begin(double time) {
  return {SVGAnimationEvent::Type::Begin, time};
}

Boundary End(double time) {
  return {SVGAnimationEvent::Type::End, time};
}

/// The begins and ends of all animations of \p document up to 100 seconds, in time order.
std::vector<Boundary> Boundaries(SVGDocument& document) {
  std::vector<Boundary> result;
  for (const SVGAnimationEvent& event : document.animationEvents(-1, 100).events) {
    if (event.type != SVGAnimationEvent::Type::Repeat) {
      result.push_back({event.type, event.time});
    }
  }
  return result;
}

/// The animated attributes of `#r` at \p time: `x` as "a", `y` as "b" and `width` as "c".
std::string ActiveAt(SVGDocument& document, double time) {
  components::AnimationSystem().advance(document.registry(), time);
  const Entity target = document.querySelector("#r").value().entityHandle().entity();
  const auto* values = document.registry().try_get<components::AnimatedValuesComponent>(target);
  std::string result;
  for (const auto& [name, letter] :
       {std::pair("x", 'a'), std::pair("y", 'b'), std::pair("width", 'c')}) {
    if (values != nullptr &&
        (values->overrides.contains(name) || values->contextualLengths.contains(name))) {
      result += letter;
    }
  }
  return result.empty() ? "-" : result;
}

/// Each change of \ref ActiveAt in the first 13 seconds, for animations that change at multiples of
/// 0.25 seconds. For example, "0:a 1:b" if `x` is animated for a second and `y` from then on.
std::string Activity(SVGDocument& document) {
  std::ostringstream result;
  std::string last;
  for (double time = 0; time < 13; time += 0.25) {
    const std::string active = ActiveAt(document, time + 0.125);
    if (active != last) {
      result << (last.empty() ? "" : " ") << time << ":" << active;
      last = active;
    }
  }
  return result.str();
}

/// Parses `#r` with a `<set>` with the given timing for each of `x`, `y` and `width`, with the ids
/// `a`, `b` and `c`. An empty timing leaves the animation out. \p others follows them in `#r`.
SVGDocument ParseCycle(std::string_view a, std::string_view b = "", std::string_view c = "",
                       std::string_view others = "") {
  std::string content = R"(<rect id="r">)";
  for (const auto& [id, name, timing] :
       {std::tuple("a", "x", a), std::tuple("b", "y", b), std::tuple("c", "width", c)}) {
    if (!timing.empty()) {
      content += std::string("<set id='") + id + "' attributeName='" + name + "' to='1' " +
                 std::string(timing) + "/>";
    }
  }
  return ParseContent(content + std::string(others) + "</rect>");
}

/// The first \p count frame times after 0, each asked for at the one before it.
std::vector<double> NextFrameTimes(SVGDocument& document, int count) {
  std::vector<double> times;
  for (int i = 0; i < count; ++i) {
    document.setTime(times.empty() ? 0 : times.back());
    const auto next = components::AnimationSystem().nextAnimationFrameTime(document.registry());
    if (!next) {
      break;
    }
    times.push_back(*next);
  }
  return times;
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

/// @test An event named in `end` is still ignored while the animation is not active.
TEST(SVGAnimationElementTests, EndEventBeforeTheBeginIsIgnored) {
  auto document = ParseTiming(R"(begin="indefinite" end="click" dur="10s")");
  SVGAnimationElement animation = AnimationById(document, "#a");
  EXPECT_THAT(document.dispatchAnimationEvent("click", *animation.targetElement()), Eq(false));
  EXPECT_THAT(animation.beginElement(), Eq(true));
  document.setTime(3);
  EXPECT_THAT(document.dispatchAnimationEvent("click", *animation.targetElement()), Eq(true));
  EXPECT_THAT(Boundaries(document), ElementsAre(Begin(0), End(3)));
}

/// @test A `dur` of zero or below is ignored, which leaves the simple duration indefinite. The
/// other attributes still limit the active duration.
TEST(SVGAnimationElementTests, DurationNotAboveZeroIsIndefinite) {
  for (const std::string dur : {"0s", "0", "-1s"}) {
    SCOPED_TRACE(dur);
    const auto boundaries = [&](std::string_view limits) {
      auto document = ParseTiming("begin='2s' dur='" + dur + "' " + std::string(limits));
      return Boundaries(document);
    };
    EXPECT_THAT(boundaries(""), ElementsAre(Begin(2)));
    EXPECT_THAT(boundaries("repeatCount='2'"), ElementsAre(Begin(2)));
    EXPECT_THAT(boundaries("repeatDur='3s'"), ElementsAre(Begin(2), End(5)));
    EXPECT_THAT(boundaries("max='3s'"), ElementsAre(Begin(2), End(5)));
    EXPECT_THAT(boundaries("end='4s'"), ElementsAre(Begin(2), End(4)));
  }
}

/// @test There is no interval when every specified end is before the begin, unless an event could
/// still supply a later end.
TEST(SVGAnimationElementTests, NoIntervalWhenEveryEndIsBeforeTheBegin) {
  struct Case {
    std::string_view timing;  // Refers to a string literal.
    std::vector<Boundary> boundaries;
  };
  const std::vector<Case> cases = {
      {R"(begin="5s" end="2s" dur="4s")", {}},
      {R"(end="-1s" dur="4s")", {}},
      {R"(begin="5s" end="2s" dur="4s" min="3s")", {}},
      {R"(begin="5s" end="2s; 7s" dur="4s")", {Begin(5), End(7)}},
      {R"(begin="5s" end="5s" dur="4s")", {Begin(5), End(5)}},
      {R"(begin="0s; 5s" end="2s" dur="4s")", {Begin(0), End(2)}},
      {R"(begin="0s; 5s; 8s" end="2s; 6s" dur="4s")", {Begin(0), End(2), Begin(5), End(6)}},
      // An end that ended the interval before does not end the next one as it begins.
      {R"(begin="0s; 2s" end="2s; 4s" dur="9s")", {Begin(0), End(2), Begin(2), End(4)}},
      {R"(begin="0s; 2s" end="2s" dur="9s")", {Begin(0), End(2)}},
      {R"(begin="0s; 2s" end="2s; indefinite" dur="9s")", {Begin(0), End(2), Begin(2), End(11)}},
      // The second begin ends the first interval, although no interval follows.
      {R"(begin="0s; 3s" end="2s" dur="9s" min="4s")", {Begin(0), End(3)}},
      {R"(begin="0s; 3s" end="2s" dur="9s" min="4s" restart="whenNotActive")", {Begin(0), End(4)}},
      // Ends that are still open.
      {R"(begin="5s" end="2s; indefinite" dur="4s")", {Begin(5), End(9)}},
      {R"(begin="5s" end="2s; click" dur="4s")", {Begin(5), End(9)}},
      {R"x(begin="5s" end="2s; missing.repeat(1)" dur="4s")x", {Begin(5), End(9)}},
      {R"x(begin="5s" end="2s; repeat(2)" dur="4s")x", {Begin(5), End(9)}},
      {R"x(begin="5s" end="2s; accessKey(a)" dur="4s")x", {Begin(5), End(9)}},
      {R"x(begin="5s" end="2s; accessKey(.)+1s" dur="4s")x", {Begin(5), End(9)}},
      {R"(begin="5s" end="2s; missing.end" dur="4s")", {Begin(5), End(9)}},
      {R"(begin="5s" end="missing.end" dur="4s")", {Begin(5), End(9)}},
      {R"(begin="5s" end="" dur="4s")", {Begin(5), End(9)}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.timing);
    auto document = ParseTiming(test.timing);
    EXPECT_THAT(Boundaries(document), ElementsAreArray(test.boundaries));
  }
}

/// @test Ends that depend on another animation count once that animation has an interval, and an
/// animation without an interval starts nothing that depends on it.
TEST(SVGAnimationElementTests, NoIntervalWithSyncbaseEnds) {
  const auto boundaries = [](std::string_view source, std::string_view end) {
    auto document = ParseContent("<rect id='r'><set id='source' attributeName='x' to='1' " +
                                 std::string(source) + "/><set id='a' attributeName='y' to='1' " +
                                 "begin='5s' dur='4s' end='" + std::string(end) +
                                 "'/><set attributeName='width' to='1' begin='a.begin+20s' "
                                 "dur='1s'/></rect>");
    return Boundaries(document);
  };
  EXPECT_THAT(boundaries("begin='1s' dur='1s'", "source.end"), ElementsAre(Begin(1), End(2)));
  EXPECT_THAT(boundaries("begin='1s' dur='6s'", "source.end"),
              ElementsAre(Begin(1), Begin(5), End(7), End(7), Begin(25), End(26)));
  EXPECT_THAT(boundaries("begin='1s'", "2s; source.end"),
              ElementsAre(Begin(1), Begin(5), End(9), Begin(25), End(26)))
      << "The end of an animation that does not end is not resolved";
  EXPECT_THAT(boundaries("begin='indefinite'", "2s; source.begin"), testing::IsEmpty());
}

/// @test The first interval must end after the document begins, or begin and end as it begins.
/// See https://www.w3.org/TR/SMIL3/smil-timing.html#Timing-BeginEnd-LC-Start
TEST(SVGAnimationElementTests, IntervalsBeforeTheDocumentBeginsAreSkipped) {
  struct Case {
    std::string_view a;  // The timings and the activity refer to string literals.
    std::string_view b;
    std::string_view activity;
    std::optional<double> start;  ///< The start time of `a` at 0.5 seconds.
  };
  const std::vector<Case> cases = {
      {R"(begin="-5s" dur="2s" fill="freeze")", "", "0:-", std::nullopt},
      {R"(begin="-5s" dur="2s" repeatCount="2" fill="freeze")", "", "0:-", std::nullopt},
      {R"(begin="-5s" end="-3s" fill="freeze")", "", "0:-", std::nullopt},
      {R"(begin="-2s" dur="2s" fill="freeze")", "", "0:-", std::nullopt},
      {R"(begin="-2s" end="0s" fill="freeze")", "", "0:-", std::nullopt},
      {R"(begin="-5s; 3s" dur="2s" fill="freeze")", "", "0:- 3:a", 3},
      {R"(begin="-5s; 3s" dur="2s" restart="never")", "", "0:- 3:a 5:-", 3},
      {R"(begin="-5s" dur="2s")", R"(begin="a.end+4s" dur="1s")", "0:-", std::nullopt},
      {R"(begin="-5s; 3s" dur="2s")", R"(begin="a.end+4s" dur="1s")", "0:- 3:a 5:- 9:b 10:-", 3},
      // An interval that reaches past the document begin.
      {R"(begin="-5s" dur="2s" repeatCount="3" fill="freeze")", "", "0:a", -5},
      {R"(begin="-5s" dur="2s" min="6s" fill="freeze")", "", "0:a", -5},
      {R"(begin="-5s; -1s" dur="2s")", "", "0:a 1:-", -1},
      {R"(begin="0s" end="0s" fill="freeze")", "", "0:a", std::nullopt},
      // Only the first interval must reach past it. The next begin can end that one earlier.
      {R"(begin="-5s; -4s" dur="7s" restart="always")", "", "0:a 3:-", -4},
      {R"(begin="-5s; -4s; 6s" end="-3s; 8s" dur="7s")", "", "0:- 6:a 8:-", 6},
      // The begin of `b` cuts its first interval short before the end of `a` moves to 0.
      {R"(begin="-0.5s; 0s" dur="4s")",
       R"(begin="-1.5s; a.begin-0.25s" end="a.end; -2.25s" dur="2s" fill="freeze")", "0:a 4:-", 0},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(std::string(test.a) + " " + std::string(test.b));
    auto document = ParseCycle(test.a, test.b);
    EXPECT_THAT(Activity(document), StrEq(test.activity));
    EXPECT_THAT(Activity(document), StrEq(test.activity)) << "After seeking back to the start";
    document.setTime(0.5);
    const testing::Matcher<Expected<double, DomError>> matchesStart =
        test.start ? testing::Matcher<Expected<double, DomError>>(HoldsValue(*test.start))
                   : IsDomError(DomErrorType::InvalidStateError);
    EXPECT_THAT(AnimationById(document, "#a").getStartTime(), matchesStart);
  }
}

/// @test A cycle whose first animation is over before the document begins starts with its next
/// begin.
TEST(SVGAnimationElementTests, TimingCycleSkipsIntervalsBeforeTheDocumentBegins) {
  constexpr std::string_view kNext = R"(begin="a.end" dur="1s")";
  auto over = ParseCycle(R"(begin="-5s; b.end" dur="1s")", kNext);
  EXPECT_THAT(Activity(over), StrEq("0:-"));
  auto later = ParseCycle(R"(begin="-5s; 9s; b.end" dur="1s")", kNext);
  EXPECT_THAT(Activity(later), StrEq("0:- 9:a 10:b 11:a 12:b"));
}

/// @test `beginElementAt` with a time in the past. The interval counts if it ends after the
/// document begins.
TEST(SVGAnimationElementTests, BeginElementInThePast) {
  constexpr std::string_view kTiming = R"(begin="indefinite" dur="2s" fill="freeze")";
  auto beforeDocument = ParseCycle(kTiming);
  EXPECT_THAT(AnimationById(beforeDocument, "#a").beginElementAt(-5), Eq(true));
  EXPECT_THAT(Activity(beforeDocument), StrEq("0:-"));

  auto document = ParseTiming(kTiming);
  document.setTime(10);
  EXPECT_THAT(AnimationById(document, "#a").beginElementAt(-5), Eq(true));
  EXPECT_THAT(Boundaries(document), ElementsAre(Begin(5), End(7)));
}

/// @test `endElementAt` can supply the missing end.
TEST(SVGAnimationElementTests, EndElementSuppliesAMissingEnd) {
  auto document = ParseTiming(R"(begin="5s" end="2s" dur="4s")");
  EXPECT_THAT(AnimationById(document, "#a").endElementAt(7), Eq(true));
  EXPECT_THAT(Boundaries(document), ElementsAre(Begin(5), End(7)));
}

/// @test An "indefinite" begin takes none of the places for times added at runtime, so a full list
/// does not stop the other animations.
TEST(SVGAnimationElementTests, IndefiniteBeginLeavesRoomForRuntimeBegins) {
  auto document = ParseContent(R"(<rect>
      <set id="a" attributeName="fill" to="red" begin="indefinite" dur="1s"/>
      <set attributeName="x" to="1" begin="1s" dur="1s"/></rect>)");
  SVGAnimationElement animation = AnimationById(document, "#a");
  for (int i = 0; i < 1024; ++i) {
    ASSERT_THAT(animation.beginElementAt(200 + i), Eq(true)) << i;
  }
  EXPECT_THAT(Boundaries(document), ElementsAre(Begin(1), End(2)));
}

/// @test An "indefinite" end takes none of the places for times added at runtime.
TEST(SVGAnimationElementTests, IndefiniteEndLeavesRoomForRuntimeEnds) {
  auto document = ParseTiming(R"(begin="5s" end="indefinite" dur="4s")");
  SVGAnimationElement animation = AnimationById(document, "#a");
  for (int i = 0; i < 1024; ++i) {
    ASSERT_THAT(animation.endElementAt(200 + i), Eq(true)) << i;
  }
  EXPECT_THAT(Boundaries(document), ElementsAre(Begin(5), End(9)));
}

/// @test Animations that keep undoing each other's interval settle, and the other animations run.
/// In these cases the result does not depend on how many others there are.
TEST(SVGAnimationElementTests, ContradictoryTimingCycleLeavesOthersRunning) {
  struct Case {
    std::string_view name;   // Refers to a string literal.
    std::string_view cycle;  // Refers to a string literal.
    std::vector<Boundary> boundaries;
  };
  const std::vector<Case> cases = {
      {"one interval",
       R"(<set id="a" attributeName="x" to="1" begin="5s" end="b.begin" dur="4s"/>
          <set id="b" attributeName="y" to="1" begin="a.begin-3s" dur="1s"/>)",
       {Begin(2), End(3)}},
      {"one interval, reverse order",
       R"(<set id="b" attributeName="y" to="1" begin="a.begin-3s" dur="1s"/>
          <set id="a" attributeName="x" to="1" begin="5s" end="b.begin" dur="4s"/>)",
       {Begin(2), End(3)}},
      {"two intervals",
       R"(<set id="a" attributeName="x" to="1" begin="0s; 5s" end="b.begin" dur="4s"/>
          <set id="b" attributeName="y" to="1" begin="a.begin-3s" dur="1s"/>)",
       {Begin(0), End(2), Begin(2), End(3)}},
      {"ring",
       R"(<set id="a" attributeName="x" to="1" begin="5s" end="b.begin-3s" dur="1s"/>
          <set id="b" attributeName="y" to="1" begin="5s" end="c.begin-3s" dur="2s"/>
          <set id="c" attributeName="height" to="1" begin="5s" end="a.begin-3s" dur="3s"/>)",
       {Begin(5), End(7)}},
  };
  for (const Case& test : cases) {
    for (const int others : {1, 2, 3, 4}) {
      SCOPED_TRACE(std::string(test.name) + ", others: " + std::to_string(others));
      std::string content = "<rect>" + std::string(test.cycle);
      std::vector<Boundary> expected = test.boundaries;
      for (int i = 0; i < others; ++i) {
        const int begin = 10 * (i + 1);
        content +=
            "<set attributeName='width' to='1' dur='1s' begin='" + std::to_string(begin) + "s'/>";
        expected.push_back(Begin(begin));
        expected.push_back(End(begin + 1));
      }
      auto document = ParseContent(content + "</rect>");
      EXPECT_THAT(Boundaries(document), ElementsAreArray(expected));
    }
  }

  // Each change of `a` moves its own end half a second later. How the two settle is not specified.
  std::string content = R"(<rect>
      <set id="a" attributeName="x" to="1" begin="b.begin" end="a.end+0.5s"/>
      <set id="b" attributeName="y" to="1" begin="0.75s; 1.75s" end="a.end-1s" dur="2s"/>)";
  std::vector<Boundary> expected;
  for (const int begin : {10, 20, 30, 40}) {
    SCOPED_TRACE(begin);
    content +=
        "<set attributeName='width' to='1' dur='1s' begin='" + std::to_string(begin) + "s'/>";
    expected.push_back(Begin(begin));
    expected.push_back(End(begin + 1));
    auto document = ParseContent(content + "</rect>");
    EXPECT_THAT(Boundaries(document), IsSupersetOf(expected));
  }
}

/// @test Without a cycle, an interval that comes and goes while the timeline is resolved reaches
/// every dependent, however long the chain is.
TEST(SVGAnimationElementTests, AlternatingTimingChainSettles) {
  // Each animation runs only if the one after it does not. They are resolved in document order, so
  // each of them changes once for every animation after it.
  constexpr int kLength = 40;
  std::string content = "<rect>";
  for (int i = 0; i < kLength; ++i) {
    const std::string next = "a" + std::to_string(i + 1);
    content += "<set id='a" + std::to_string(i) + "' attributeName='x' to='1' begin='" +
               std::to_string(i) + "s' dur='1s'" +
               (i + 1 < kLength ? " end='" + next + ".begin-50s'" : "") + "/>";
  }
  auto document = ParseContent(content + "</rect>");
  std::vector<Boundary> expected;
  for (int i = 1; i < kLength; i += 2) {
    expected.push_back(Begin(i));
    expected.push_back(End(i + 1));
  }
  EXPECT_THAT(Boundaries(document), ElementsAreArray(expected));
}

/// @test A value of zero or below is ignored for each attribute that sets a duration, except that a
/// `min` of zero has no effect anyway.
TEST(SVGAnimationElementTests, DurationAttributesNotAboveZeroAreIgnored) {
  const std::vector<std::pair<std::string_view, std::vector<Boundary>>> cases = {
      {R"(dur="4s" repeatDur="0s")", {Begin(1), End(5)}},
      {R"(dur="4s" repeatDur="-1s")", {Begin(1), End(5)}},
      {R"(dur="2s" repeatDur="0s" repeatCount="2")", {Begin(1), End(5)}},
      {R"(repeatDur="0s")", {Begin(1)}},
      {R"(dur="4s" repeatCount="0")", {Begin(1), End(5)}},
      {R"(dur="4s" repeatCount="-1")", {Begin(1), End(5)}},
      {R"(dur="2s" repeatCount="0" repeatDur="5s")", {Begin(1), End(6)}},
      {R"(dur="4s" max="0s")", {Begin(1), End(5)}},
      {R"(dur="4s" max="-1s")", {Begin(1), End(5)}},
      {R"(dur="1s" min="3s" max="0s")", {Begin(1), End(4)}},
      {R"(dur="1s" min="3s" max="-1s")", {Begin(1), End(4)}},
      {R"(dur="2s" min="0s")", {Begin(1), End(3)}},
      {R"(dur="2s" min="-1s")", {Begin(1), End(3)}},
      {R"(dur="0s")", {Begin(1)}},
      {R"(dur="-1s")", {Begin(1)}},
  };
  for (const auto& [timing, boundaries] : cases) {
    SCOPED_TRACE(timing);
    auto document = ParseTiming(R"(begin="1s" )" + std::string(timing));
    EXPECT_THAT(Boundaries(document), ElementsAreArray(boundaries));
  }
}

/// @test Animations that start each other in turn repeat.
/// See https://www.w3.org/TR/SMIL3/smil-timing.html#Timing-BeginEnd-Cycles
TEST(SVGAnimationElementTests, TimingCycleRepeats) {
  struct Case {
    std::string_view name;  // This and the timings refer to string literals.
    std::string_view a;
    std::string_view b;
    std::string_view c;
    std::string_view activity;
  };
  const std::vector<Case> cases = {
      {"itself, by its end", R"(begin="0s; a.end+1s" dur="1s")", "", "",
       "0:a 1:- 2:a 3:- 4:a 5:- 6:a 7:- 8:a 9:- 10:a 11:- 12:a"},
      {"itself, by its begin", R"(begin="0s; a.begin+2s" dur="1s")", "", "",
       "0:a 1:- 2:a 3:- 4:a 5:- 6:a 7:- 8:a 9:- 10:a 11:- 12:a"},
      {"itself, without a gap", R"(begin="0s; a.end" dur="1s")", "", "", "0:a"},
      {"two", R"(begin="0s; b.end" dur="1s")", R"(begin="a.end" dur="1s")", "",
       "0:a 1:b 2:a 3:b 4:a 5:b 6:a 7:b 8:a 9:b 10:a 11:b 12:a"},
      {"two, starting with the second", R"(begin="b.end" dur="1s")",
       R"(begin="0s; a.end" dur="1s")", "",
       "0:b 1:a 2:b 3:a 4:b 5:a 6:b 7:a 8:b 9:a 10:b 11:a 12:b"},
      {"three", R"(begin="0s; c.end" dur="1s")", R"(begin="a.end" dur="1s")",
       R"(begin="b.end" dur="1s")", "0:a 1:b 2:c 3:a 4:b 5:c 6:a 7:b 8:c 9:a 10:b 11:c 12:a"},
      {"offsets", R"(begin="1s; b.end+0.5s" dur="1s")", R"(begin="a.end+0.5s" dur="1s")", "",
       "0:- 1:a 2:- 2.5:b 3.5:- 4:a 5:- 5.5:b 6.5:- 7:a 8:- 8.5:b 9.5:- 10:a 11:- 11.5:b 12.5:-"},
      {"negative offsets", R"(begin="0s; b.end-0.5s" dur="2s")", R"(begin="a.end-0.5s" dur="2s")",
       "",
       "0:a 1.5:ab 2:b 3:ab 3.5:a 4.5:ab 5:b 6:ab 6.5:a 7.5:ab 8:b 9:ab 9.5:a 10.5:ab 11:b 12:ab "
       "12.5:a"},
      {"a begin before the one it depends on", R"(begin="4s; b.end+3s" dur="1s")",
       R"(begin="a.begin-1s" dur="1s")", "", "0:- 3:b 4:a 5:- 6:b 7:a 8:- 9:b 10:a 11:- 12:b"},
      {"example 3 of SMIL 3", R"(begin="0; b.begin+2s" dur="3s")", R"(begin="a.begin+2s" dur="3s")",
       "", "0:a 2:ab 3:b 4:ab 5:a 6:ab 7:b 8:ab 9:a 10:ab 11:b 12:ab"},
      {"two starts", R"(begin="0s; 0.5s; b.end" dur="1s")", R"(begin="a.end" dur="1s")", "",
       "0:a 0.5:ab"},
      {"an animation that depends on the cycle", R"(begin="0s; b.end" dur="2s")",
       R"(begin="a.end" dur="2s")", R"(begin="b.begin+0.5s" dur="1s")",
       "0:a 2:b 2.5:bc 3.5:b 4:a 6:b 6.5:bc 7.5:b 8:a 10:b 10.5:bc 11.5:b 12:a"},
      {"an animation that begins before the cycle it depends on", R"(begin="1.5s; b.end" dur="2s")",
       R"(begin="a.end" dur="2s")", R"(begin="1s; a.begin-1s" dur="0.25s")",
       "0:- 0.5:c 0.75:- 1:c 1.25:- 1.5:a 3.5:b 4.5:bc 4.75:b 5.5:a 7.5:b 8.5:bc 8.75:b 9.5:a "
       "11.5:b 12.5:bc 12.75:b"},
      {"an animation outside the cycle", R"(begin="0s; b.end" dur="3s")",
       R"(begin="a.end" dur="3s")", R"(begin="1s; 8s" dur="1s")",
       "0:a 1:ac 2:a 3:b 6:a 8:ac 9:b 12:a"},
      {"an end that cuts each interval short", R"(begin="0s; b.end" dur="3s" end="b.begin; 100s")",
       R"(begin="a.begin+2s" dur="1s")", "", "0:a 2:b 3:a 5:b 6:a 8:b 9:a 11:b 12:a"},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.name);
    auto document = ParseCycle(test.a, test.b, test.c);
    EXPECT_THAT(Activity(document), StrEq(test.activity));
  }
}

/// @test An animation that depends on the end of an animation in a cycle runs in every lap, also if
/// each lap cuts that end short.
TEST(SVGAnimationElementTests, TimingCycleKeepsDependentsRunning) {
  constexpr std::string_view kOthers = R"(
      <set attributeName="height" to="1" begin="0s" dur="1s"/>
      <set attributeName="height" to="1" begin="1s" dur="1s"/>
      <set attributeName="height" to="1" begin="2s" dur="1s"/>)";
  for (const std::string_view others : {std::string_view(), kOthers}) {
    SCOPED_TRACE(others.empty() ? "alone" : "with other animations");
    auto itself = ParseCycle(R"(begin="0s; a.begin+2s" dur="2.5s")",
                             R"(begin="a.end-1s" dur="0.5s")", "", others);
    auto two = ParseCycle(R"(begin="0s; b.begin+1s" dur="3s")", R"(begin="a.begin+1s" dur="1s")",
                          R"(begin="a.end-1.5s" dur="0.25s")", others);
    for (int lap = 0; lap < 60; ++lap) {
      SCOPED_TRACE(lap);
      const double begin = 2.0 * lap;
      // Cutting `a` short at the next lap's begin does not move a dependent whose planned start
      // already occurred before the restart.
      EXPECT_THAT(ActiveAt(itself, begin + 0.875), StrEq("a"));
      EXPECT_THAT(ActiveAt(itself, begin + 1.125), StrEq("a"));
      EXPECT_THAT(ActiveAt(itself, begin + 1.625), StrEq("ab"));
      EXPECT_THAT(ActiveAt(two, begin + 0.625), StrEq("a"));
      EXPECT_THAT(ActiveAt(two, begin + 0.875), StrEq("a"));
      EXPECT_THAT(ActiveAt(two, begin + 1.125), StrEq("ab"));
      EXPECT_THAT(ActiveAt(two, begin + 1.625), StrEq("abc"));
    }
  }
}

/// @test A cycle that cannot go on ends, and one without a start does not begin.
TEST(SVGAnimationElementTests, TimingCycleEnds) {
  struct Case {
    std::string_view name;  // This and the timings refer to string literals.
    std::string_view a;
    std::string_view b;
    std::string_view c;
    std::string_view activity;
  };
  const std::vector<Case> cases = {
      {"itself, without a start", R"(begin="a.end" dur="1s")", "", R"(dur="1s")", "0:c 1:-"},
      {"two, without a start", R"(begin="b.end" dur="1s")", R"(begin="a.end" dur="1s")",
       R"(begin="1s" dur="1s")", "0:- 1:c 2:-"},
      {"a lap without duration", R"(begin="0s; b.end-2s" dur="1s")", R"(begin="a.end" dur="1s")",
       "", "0:a 1:b 2:-"},
      {"backwards", R"(begin="4s; b.end-3s" dur="1s")", R"(begin="a.end" dur="1s")", "",
       "0:- 4:a 5:b 6:-"},
      {"example 4 of SMIL 3", R"(begin="0; b.begin-1s" dur="10s")",
       R"(begin="a.begin-1s" dur="10s")", "", "0:ab 9:a 10:-"},
      {"no end is left", R"(begin="0s; b.end" end="a.begin+1s")", R"(begin="a.end" dur="1s")", "",
       "0:a 1:b 2:-"},
      {"no end is left, by the other one", R"(begin="0s; b.end" end="b.begin")",
       R"(begin="a.begin+2s" dur="1s")", "", "0:a 2:b 3:-"},
      {"ends of each other", R"(begin="0s; b.end" dur="3s" end="b.begin")",
       R"(begin="a.begin+2s" dur="2s" end="a.end+1s")", "", "0:a 2:b 3:-"},
      {"an interval of zero length", R"(begin="0s; b.end" end="a.begin")",
       R"(begin="a.end" dur="1s")", "", "0:b 1:-"},
      {"only intervals of zero length", R"(begin="0s; b.end" end="a.begin")",
       R"(begin="a.end" end="b.begin")", R"(dur="3s")", "0:c 3:-"},
      {"restart never", R"(begin="0s; b.end" dur="1s" restart="never")",
       R"(begin="a.end" dur="1s")", "", "0:a 1:b 2:-"},
      {"restart whenNotActive", R"(begin="0s; b.begin+1s" dur="3s" restart="whenNotActive")",
       R"(begin="a.begin+1s" dur="1s")", "", "0:a 1:ab 2:a 3:-"},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.name);
    auto document = ParseCycle(test.a, test.b, test.c);
    EXPECT_THAT(Activity(document), StrEq(test.activity));
  }
}

/// @test A cycle gives the same result at a time whether the document was played or sought to it.
TEST(SVGAnimationElementTests, TimingCycleSeeks) {
  auto document = ParseCycle(R"(begin="0s; c.end" dur="1s")", R"(begin="a.end" dur="1s")",
                             R"(begin="b.end" dur="1s")");
  for (const auto& [time, active] :
       std::vector<std::pair<double, std::string_view>>{{100.625, "b"},
                                                        {1000.625, "b"},
                                                        {3600.625, "a"},
                                                        {3.625, "a"},
                                                        {0.625, "a"},
                                                        {-1, "-"},
                                                        {2.625, "c"}}) {
    SCOPED_TRACE(time);
    EXPECT_THAT(ActiveAt(document, time), StrEq(active));
  }
}

/// @test Start times and events of a cycle, at the current time and far ahead.
TEST(SVGAnimationElementTests, TimingCycleQueries) {
  auto document = ParseCycle(R"(begin="0s; b.end" dur="1s")", R"(begin="a.end" dur="1s")",
                             R"(begin="b.begin" dur="0.5s")");
  const SVGAnimationElement a = AnimationById(document, "#a");
  const SVGAnimationElement b = AnimationById(document, "#b");
  const SVGAnimationElement c = AnimationById(document, "#c");
  for (const auto& [time, startA, startB, startC] :
       std::vector<std::tuple<double, double, double, double>>{{0, 0, 1, 1},
                                                               {0.5, 0, 1, 1},
                                                               {1.75, 2, 1, 3},
                                                               {1000.5, 1000, 1001, 1001},
                                                               {3.25, 4, 3, 3}}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    EXPECT_THAT(a.getStartTime(), Optional(startA));
    EXPECT_THAT(b.getStartTime(), Optional(startB));
    EXPECT_THAT(c.getStartTime(), Optional(startC));
  }

  document.setTime(0);
  const SVGAnimationEventBatch batch = document.animationEvents(999.5, 1001);
  EXPECT_THAT(batch.complete, Eq(true));
  std::vector<Boundary> boundaries;
  for (const SVGAnimationEvent& event : batch.events) {
    boundaries.push_back({event.type, event.time});
  }
  EXPECT_THAT(boundaries, testing::UnorderedElementsAre(End(1000), Begin(1000), End(1001),
                                                        Begin(1001), Begin(1001)));
}

/// @test Start times before a cycle begins take the first end into account.
TEST(SVGAnimationElementTests, TimingCycleQueriesBeforeTheBegin) {
  auto document = ParseCycle(R"(begin="b.end" dur="1s")",
                             R"(begin="1.5s; a.begin+2s" end="b.begin+0.25s" dur="1s")");
  for (const double time : {0.0, 1.0, 1.625}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    EXPECT_THAT(AnimationById(document, "#a").getStartTime(), Optional(1.75));
    EXPECT_THAT(AnimationById(document, "#b").getStartTime(), Optional(1.5));
  }
}

/// @test An animation can begin when only a later lap of a cycle supplies its end. The next frame
/// time includes that begin.
TEST(SVGAnimationElementTests, TimingCycleNextFrameTime) {
  auto document =
      ParseCycle(R"(begin="1s; c.end-0.25s" dur="2s")", R"(begin="a.end-0.25s" dur="1s")",
                 R"(begin="b.end-0.25s" dur="2s")",
                 R"(<set attributeName="height" to="1" begin="5s" end="a.begin-0.5s" dur="9s"/>)");
  EXPECT_THAT(NextFrameTimes(document, 9), ElementsAre(1, 2.75, 3, 3.5, 3.75, 5, 5.25, 5.5, 7));
}

/// @test The same, if the animation begins at the end of its previous interval.
TEST(SVGAnimationElementTests, TimingCycleNextFrameTimeAtTheLastEnd) {
  auto document = ParseCycle(R"(begin="0s; a.begin+6s" dur="1s")", "", "",
                             R"(<animate attributeName="y" from="0" to="9" begin="0s; 5s"
                                         end="a.begin-1s" dur="2s" min="5s" fill="freeze"/>)");
  document.setTime(2);
  EXPECT_THAT(components::AnimationSystem().nextAnimationFrameTime(document.registry()),
              Optional(5));
}

/// @test A begin after the last end is not a frame time if no cycle can supply another end.
TEST(SVGAnimationElementTests, TimingCycleNextFrameTimeWithFixedEnd) {
  auto document =
      ParseCycle(R"(begin="0s; a.begin+4s" dur="1s")", "", "",
                 R"(<set attributeName="height" to="1" begin="a.begin+0.5s" end="1s" dur="9s"/>)");
  EXPECT_THAT(NextFrameTimes(document, 6), ElementsAre(0.5, 1, 4, 5, 8, 9));
}

/// @test A begin that `restart` rules out is not a frame time.
TEST(SVGAnimationElementTests, TimingCycleNextFrameTimeWithRestart) {
  constexpr std::string_view kCycle = R"(begin="0s; a.begin+4s" dur="1s")";
  auto never = ParseCycle(kCycle, "", "",
                          R"(<set attributeName="height" to="1" begin="0.5s; 7s"
                                  end="a.begin-1.5s" dur="9s" restart="never"/>)");
  EXPECT_THAT(NextFrameTimes(never, 7), ElementsAre(0.5, 1, 2.5, 4, 5, 8, 9));
  auto whenNotActive = ParseCycle(kCycle, "", "",
                                  R"(<set attributeName="height" to="1" begin="0.5s; 7s"
                                          end="a.begin-1.5s" dur="9s" min="9s"
                                          restart="whenNotActive"/>)");
  EXPECT_THAT(NextFrameTimes(whenNotActive, 7), ElementsAre(0.5, 1, 4, 5, 8, 9, 9.5));
}

/// @test A document edited while a cycle runs behaves like the edited markup.
TEST(SVGAnimationElementTests, TimingCycleFollowsEdits) {
  constexpr std::string_view kFirst = R"(begin="0s; b.end" dur="1s")";
  auto document = ParseCycle(kFirst, R"(begin="a.end" dur="1s")");
  EXPECT_THAT(ActiveAt(document, 5.125), StrEq("b"));

  AnimationById(document, "#b").setAttribute("dur", "2s");
  auto expected = ParseCycle(kFirst, R"(begin="a.end" dur="2s")");
  EXPECT_THAT(Activity(document), StrEq("0:a 1:b 3:a 4:b 6:a 7:b 9:a 10:b 12:a"));
  EXPECT_THAT(Activity(expected), StrEq("0:a 1:b 3:a 4:b 6:a 7:b 9:a 10:b 12:a"));

  AnimationById(document, "#a").setAttribute("begin", "0s");
  EXPECT_THAT(Activity(document), StrEq("0:a 1:b 3:-"));

  AnimationById(document, "#a").setAttribute("begin", "0s; b.end");
  document.querySelector("#b")->remove();
  EXPECT_THAT(Activity(document), StrEq("0:a 1:-"));
}

/// @test A cycle without a start runs after `beginElement`.
TEST(SVGAnimationElementTests, BeginElementStartsTimingCycle) {
  auto document = ParseCycle(R"(begin="b.end" dur="1s")", R"(begin="a.end" dur="1s")");
  document.setTime(2);
  EXPECT_THAT(AnimationById(document, "#a").beginElement(), Eq(true));
  EXPECT_THAT(Activity(document), StrEq("0:- 2:a 3:b 4:a 5:b 6:a 7:b 8:a 9:b 10:a 11:b 12:a"));
}

/// @test Begin and end calls at the same document time. The end belongs to the interval that is
/// over at that time, if there is one.
TEST(SVGAnimationElementTests, BeginAndEndElementAtTheSameTime) {
  const auto run = [](std::string_view timing, bool endFirst) {
    auto document = ParseTiming(timing);
    SVGAnimationElement animation = AnimationById(document, "#a");
    document.setTime(2);
    for (const bool end : {endFirst, !endFirst}) {
      EXPECT_THAT(end ? animation.endElement() : animation.beginElement(), Eq(true));
    }
    return Boundaries(document);
  };
  constexpr std::string_view kIdle = R"(begin="indefinite" dur="10s")";
  EXPECT_THAT(run(kIdle, true), ElementsAre(Begin(2), End(12)));
  EXPECT_THAT(run(kIdle, false), ElementsAre(Begin(2), End(2)));
  EXPECT_THAT(run(R"(begin="0s" dur="10s" restart="whenNotActive")", true),
              ElementsAre(Begin(0), End(2), Begin(2), End(12)))
      << "The end belongs to the interval that was active";
  EXPECT_THAT(run(R"(begin="0s" dur="10s")", true),
              ElementsAre(Begin(0), End(2), Begin(2), End(12)));
  EXPECT_THAT(run(R"(begin="0s" dur="10s")", false),
              ElementsAre(Begin(0), End(2), Begin(2), End(12)))
      << "The end belongs to the interval that the begin cut short";
  EXPECT_THAT(run(R"(begin="0s" dur="2s")", true), ElementsAre(Begin(0), End(2), Begin(2), End(4)))
      << "A restart when the animation ends";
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
