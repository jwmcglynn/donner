#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <future>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/RcString.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/svg/SVGAnimationQuery.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/parser/SVGParser.h"

using testing::AnyOf;
using testing::Eq;
using testing::Optional;

namespace donner::svg {
namespace {

constexpr int kIterations = 50;

SVGDocument ParseConcurrent(std::string_view source) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, sink);
  EXPECT_FALSE(parsed.hasError()) << parsed.error().reason;
  SVGDocument document = std::move(parsed).result();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  return document;
}

xml::XMLNode NodeById(SVGDocument& document, std::string_view selector) {
  return *xml::XMLNode::TryCast(document.querySelector(selector)->unsafeEntityHandle());
}

/// Call \p callback \ref kIterations times on each of four threads that start together, and run
/// \p meanwhile on the calling thread.
template <typename Callback, typename Meanwhile>
void OnFourThreads(const Callback& callback, const Meanwhile& meanwhile) {
  std::promise<void> start;
  const std::shared_future<void> started = start.get_future().share();
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&callback, started] {
      started.wait();
      for (int iteration = 0; iteration < kIterations; ++iteration) {
        callback();
      }
    });
  }
  start.set_value();
  meanwhile();
  for (std::thread& thread : threads) {
    thread.join();
  }
}

template <typename Callback>
void OnFourThreads(const Callback& callback) {
  OnFourThreads(callback, [] {});
}

/// @test Several readers fill an empty namespace cache.
TEST(XMLNamespaceConcurrencyTests, AnimationTargetWithEmptyCache) {
  SVGDocument document;
  SVGRectElement rect = SVGRectElement::Create(document);
  document.svgElement().appendChild(rect);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  OnFourThreads([&] { EXPECT_FALSE(IsAnimationTarget(rect)); });
}

/// @test Several readers use a namespace cache that parsing filled.
TEST(XMLNamespaceConcurrencyTests, AnimationTargetWithFilledCache) {
  SVGDocument document = ParseConcurrent(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r"><set attributeName="x" to="1" dur="3s"/></rect>
    </svg>)svg");
  const SVGElement rect = *document.querySelector("#r");

  OnFourThreads([&] { EXPECT_TRUE(IsAnimationTarget(rect)); });
}

/// @test Threads that share read access get the right URI, also after a later namespace change.
TEST(XMLNamespaceConcurrencyTests, NamespaceUriFollowsChangeBetweenReads) {
  SVGDocument document = ParseConcurrent(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="g" xmlns:p="urn:one"><rect id="r"/></g>
    </svg>)svg");
  const xml::XMLNode rect = NodeById(document, "#r");
  const auto expectUri = [&](std::string_view uri) {
    OnFourThreads([&] {
      document.withReadAccess([&](auto&) {
        EXPECT_THAT(rect.getNamespaceUri("p"), Optional(Eq(uri)));
        EXPECT_THAT(rect.getNamespaceUri(""), Optional(Eq("http://www.w3.org/2000/svg")));
        EXPECT_THAT(rect.getNamespaceUri("missing"), Eq(std::nullopt));
      });
    });
  };

  expectUri("urn:one");
  document.querySelector("#g")->setAttribute(xml::XMLQualifiedNameRef("xmlns", "p"), "urn:two");
  expectUri("urn:two");
}

/// @test Readers see one consistent namespace per read scope while another thread changes it.
TEST(XMLNamespaceConcurrencyTests, NamespaceUriDuringChanges) {
  SVGDocument document = ParseConcurrent(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="g" xmlns:p="urn:one"><rect id="r"/></g>
    </svg>)svg");
  SVGElement group = *document.querySelector("#g");
  const xml::XMLNode groupNode = NodeById(document, "#g");
  const xml::XMLNode rect = NodeById(document, "#r");

  OnFourThreads(
      [&] {
        document.withReadAccess([&](auto&) {
          const std::optional<RcString> uri = rect.getNamespaceUri("p");
          EXPECT_THAT(uri, Optional(AnyOf(Eq("urn:one"), Eq("urn:two"))));
          EXPECT_THAT(groupNode.getNamespaceUri("p"), Eq(uri));
        });
      },
      [&] {
        for (int iteration = 0; iteration < kIterations; ++iteration) {
          group.setAttribute(xml::XMLQualifiedNameRef("xmlns", "p"),
                             iteration % 2 == 0 ? "urn:two" : "urn:one");
        }
      });

  EXPECT_THAT(rect.getNamespaceUri("p"), Optional(Eq("urn:one")));
}

}  // namespace
}  // namespace donner::svg
