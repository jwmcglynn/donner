/**
 * Tests for FilterSystem: computed filter graph generation from SVG filter elements.
 */

#include "donner/svg/components/filter/FilterSystem.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/ReferenceResolutionBudget.h"
#include "donner/svg/components/filter/ComputedFilterResourceBudget.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/parser/SVGParser.h"

using testing::ElementsAre;
using testing::Gt;
using testing::IsEmpty;
using testing::Not;
using testing::NotNull;
using testing::SizeIs;

namespace donner::svg::components {

class FilterSystemTest : public ::testing::Test {
protected:
  SVGDocument ParseSVG(std::string_view input) {
    parser::SVGParser::Options options;
    options.enableExperimental = true;
    ParseWarningSink parseSink;
    auto maybeResult = parser::SVGParser::ParseSVG(input, parseSink, options);
    EXPECT_THAT(maybeResult, NoParseError());
    return std::move(maybeResult).result();
  }

  SVGDocument ParseAndComputeFilters(std::string_view input) {
    auto document = ParseSVG(input);
    ParseWarningSink warningSink;
    StyleSystem().computeAllStyles(document.registry(), warningSink);
    filterSystem.instantiateAllComputedComponents(document.registry(), warningSink);
    return document;
  }

  FilterSystem filterSystem;
};

// --- Gaussian blur ---

TEST_F(FilterSystemTest, GaussianBlur) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feGaussianBlur stdDeviation="5"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_FALSE(computed->filterGraph.empty());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

// --- feBlend and feComposite ---

TEST_F(FilterSystemTest, FeBlendModesReachTheGraph) {
  using Mode = filter_primitive::Blend::Mode;
  const std::pair<std::string_view, Mode> kCases[] = {
      {"normal", Mode::Normal},
      {"multiply", Mode::Multiply},
      {"screen", Mode::Screen},
      {"overlay", Mode::Overlay},
      {"darken", Mode::Darken},
      {"lighten", Mode::Lighten},
      {"color-dodge", Mode::ColorDodge},
      {"color-burn", Mode::ColorBurn},
      {"hard-light", Mode::HardLight},
      {"soft-light", Mode::SoftLight},
      {"difference", Mode::Difference},
      {"exclusion", Mode::Exclusion},
      {"hue", Mode::Hue},
      {"saturation", Mode::Saturation},
      {"color", Mode::Color},
      {"luminosity", Mode::Luminosity},
  };
  for (const auto& [keyword, expected] : kCases) {
    SCOPED_TRACE(keyword);
    SVGDocument document = ParseAndComputeFilters(
        "<svg xmlns='http://www.w3.org/2000/svg'><filter id='f'><feBlend mode='" +
        std::string(keyword) + "'/></filter></svg>");
    const auto* computed =
        document.querySelector("#f")->entityHandle().try_get<ComputedFilterComponent>();
    ASSERT_THAT(computed, NotNull());
    ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));
    const auto* primitive =
        std::get_if<filter_primitive::Blend>(&computed->filterGraph.nodes[0].primitive);
    ASSERT_THAT(primitive, NotNull());
    EXPECT_EQ(primitive->mode, expected);
  }
}

TEST_F(FilterSystemTest, FeCompositeOperatorsReachTheGraph) {
  using Operator = filter_primitive::Composite::Operator;
  const std::pair<std::string_view, Operator> kCases[] = {
      {"over", Operator::Over},
      {"in", Operator::In},
      {"out", Operator::Out},
      {"atop", Operator::Atop},
      {"xor", Operator::Xor},
      {"lighter", Operator::Lighter},
      {"arithmetic", Operator::Arithmetic},
  };
  for (const auto& [keyword, expected] : kCases) {
    SCOPED_TRACE(keyword);
    SVGDocument document = ParseAndComputeFilters(
        "<svg xmlns='http://www.w3.org/2000/svg'><filter id='f'><feComposite operator='" +
        std::string(keyword) + "'/></filter></svg>");
    const auto* computed =
        document.querySelector("#f")->entityHandle().try_get<ComputedFilterComponent>();
    ASSERT_THAT(computed, NotNull());
    ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));
    const auto* primitive =
        std::get_if<filter_primitive::Composite>(&computed->filterGraph.nodes[0].primitive);
    ASSERT_THAT(primitive, NotNull());
    EXPECT_EQ(primitive->op, expected);
  }
}

// --- feFlood ---

TEST_F(FilterSystemTest, FeFlood) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feFlood flood-color="red" flood-opacity="0.5"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

TEST_F(FilterSystemTest, FeFloodResolvesCssCurrentColorAndOpacity) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f" color="lime">
          <feFlood style="flood-color: currentColor; flood-opacity: 0.25"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));

  const auto* flood =
      std::get_if<filter_primitive::Flood>(&computed->filterGraph.nodes[0].primitive);
  ASSERT_NE(flood, nullptr);
  EXPECT_EQ(flood->floodColor, css::Color(css::RGBA(0, 0xFF, 0, 0xFF)));
  EXPECT_DOUBLE_EQ(flood->floodOpacity, 0.25);
}

TEST_F(FilterSystemTest, FeFloodExplicitColorInheritance) {
  struct TestCase {
    std::string_view svg;
    css::Color expected;
  };
  for (
      const auto& test : {
          TestCase{R"(<svg xmlns="http://www.w3.org/2000/svg">
            <style>#f { flood-color: lime !important; } filter { flood-color: red !important; }</style>
            <filter id="f"><feFlood flood-color="inherit"/></filter>
          </svg>)",
                   css::Color(css::RGBA(0, 255, 0, 255))},
          TestCase{R"(<svg xmlns="http://www.w3.org/2000/svg">
            <style>filter { flood-color: red !important; } #f { flood-color: lime !important; }</style>
            <filter id="f"><feFlood flood-color="inherit"/></filter>
          </svg>)",
                   css::Color(css::RGBA(0, 255, 0, 255))},
          TestCase{R"(<svg xmlns="http://www.w3.org/2000/svg">
            <style>filter { flood-color: red !important; } filter { flood-color: lime !important; }</style>
            <filter id="f"><feFlood flood-color="inherit"/></filter>
          </svg>)",
                   css::Color(css::RGBA(0, 255, 0, 255))},
          TestCase{R"(<svg xmlns="http://www.w3.org/2000/svg">
            <style>filter { flood-color: lime !important; } #f { flood-color: bogus !important; }</style>
            <filter id="f"><feFlood flood-color="inherit"/></filter>
          </svg>)",
                   css::Color(css::RGBA(0, 255, 0, 255))},
          TestCase{R"(<svg xmlns="http://www.w3.org/2000/svg">
            <style>#f { flood-color: lime !important; }</style>
            <filter id="f" style="flood-color: red !important">
              <feFlood flood-color="inherit"/>
            </filter>
          </svg>)",
                   css::Color(css::RGBA(255, 0, 0, 255))},
          TestCase{
              R"(<svg xmlns="http://www.w3.org/2000/svg"><style>filter { flood-color: red; } #f { flood-color: lime; }</style><filter id="f"><feFlood flood-color="inherit"/></filter></svg>)",
              css::Color(css::RGBA(0, 255, 0, 255))},
          TestCase{
              R"(<svg xmlns="http://www.w3.org/2000/svg"><style>#f { flood-color: lime !important; }</style><filter id="f" style="flood-color: blue"><feFlood flood-color="inherit"/></filter></svg>)",
              css::Color(css::RGBA(0, 255, 0, 255))},
          TestCase{
              R"(<svg xmlns="http://www.w3.org/2000/svg"><filter id="f" style="flood-color: bogus; flood-color: lime; flood-color: invalid"><feFlood flood-color="inherit"/></filter></svg>)",
              css::Color(css::RGBA(0, 255, 0, 255))},
          TestCase{
              R"(<svg xmlns="http://www.w3.org/2000/svg"><filter id="f" style="flood-color: red !important; flood-color: lime"><feFlood flood-color="inherit"/></filter></svg>)",
              css::Color(css::RGBA(255, 0, 0, 255))},
          TestCase{R"(<svg xmlns="http://www.w3.org/2000/svg">
             <filter id="f" flood-color="green"><feFlood flood-color="inherit"/></filter>
           </svg>)",
                   css::Color(css::RGBA(0, 128, 0, 255))},
          TestCase{R"(<svg xmlns="http://www.w3.org/2000/svg">
             <style>filter { flood-color: green; } feFlood { flood-color: inherit; }</style>
             <filter id="f" flood-color="red"><feFlood/></filter>
           </svg>)",
                   css::Color(css::RGBA(0, 128, 0, 255))},
          TestCase{R"(<svg xmlns="http://www.w3.org/2000/svg" flood-color="lime">
             <g style="flood-color: inherit"><filter id="f" flood-color="inherit">
               <feFlood flood-color="inherit"/>
             </filter></g>
           </svg>)",
                   css::Color(css::RGBA(0, 255, 0, 255))},
          TestCase{R"(<svg xmlns="http://www.w3.org/2000/svg">
             <filter id="f" color="green" flood-color="currentColor">
               <feFlood color="red" flood-color="inherit"/>
             </filter>
           </svg>)",
                   css::Color(css::RGBA(255, 0, 0, 255))},
          TestCase{R"(<svg xmlns="http://www.w3.org/2000/svg">
             <filter id="f" flood-color="green"><feFlood/></filter>
           </svg>)",
                   css::Color(css::RGBA(0, 0, 0, 255))},
      }) {
    SCOPED_TRACE(test.svg);
    auto document = ParseAndComputeFilters(test.svg);
    auto element = document.querySelector("#f");
    ASSERT_THAT(element, testing::Optional(testing::_));
    const auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
    ASSERT_THAT(computed, NotNull());
    ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));
    const auto* flood =
        std::get_if<filter_primitive::Flood>(&computed->filterGraph.nodes[0].primitive);
    ASSERT_THAT(flood, NotNull());
    EXPECT_THAT(flood->floodColor, test.expected);
  }
}

TEST_F(FilterSystemTest, FloodColorInheritanceTracksAncestorAndInlineMutations) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <filter id="f" flood-color="red" style="flood-color: blue">
        <feFlood id="child" flood-color="inherit"/>
      </filter>
    </svg>
  )");
  auto parent = document.querySelector("#f");
  auto child = document.querySelector("#child");
  ASSERT_THAT(parent, testing::Optional(testing::_));
  ASSERT_THAT(child, testing::Optional(testing::_));
  EXPECT_THAT(child->getComputedStyle().floodColor.get(),
              testing::Optional(css::Color(css::RGBA(0, 0, 255, 255))));
  parent->setStyle("");
  EXPECT_THAT(child->getComputedStyle().floodColor.get(),
              testing::Optional(css::Color(css::RGBA(255, 0, 0, 255))));
  parent->setAttribute("flood-color", "lime");
  EXPECT_THAT(child->getComputedStyle().floodColor.get(),
              testing::Optional(css::Color(css::RGBA(0, 255, 0, 255))));
}

TEST_F(FilterSystemTest, FeFloodInvalidCssOverlayProducesWarning) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feFlood style="flood-color: bogus; flood-opacity: bogus"/>
        </filter>
      </defs>
    </svg>
  )");

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(document.registry(), warningSink);
  filterSystem.instantiateAllComputedComponents(document.registry(), warningSink);

  EXPECT_THAT(testing::PrintToString(warningSink.warnings()),
              testing::AllOf(testing::HasSubstr("Invalid color 'bogus'"),
                             testing::HasSubstr("Invalid alpha value")));
}

// --- feOffset ---

TEST_F(FilterSystemTest, FeOffset) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feOffset dx="10" dy="10"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

// --- feComposite ---

TEST_F(FilterSystemTest, FeComposite) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feFlood flood-color="red" result="flood"/>
          <feComposite in="SourceGraphic" in2="flood" operator="over"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(2));
}

// --- feColorMatrix ---

TEST_F(FilterSystemTest, FeColorMatrix) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feColorMatrix type="saturate" values="0.5"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

// --- feBlend ---

TEST_F(FilterSystemTest, FeBlend) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feFlood flood-color="red" result="flood"/>
          <feBlend in="SourceGraphic" in2="flood" mode="multiply"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(2));
}

// --- feComponentTransfer ---

TEST_F(FilterSystemTest, FeComponentTransfer) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feComponentTransfer>
            <feFuncR type="linear" slope="0.5" intercept="0.25"/>
            <feFuncG type="identity"/>
          </feComponentTransfer>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

TEST_F(FilterSystemTest, FeComponentTransferSkipsNonFuncChildrenAndCapturesAllChannels) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feComponentTransfer>
            <desc>ignored</desc>
            <feFuncB type="table" tableValues="0 1"/>
            <feFuncA type="linear" slope="0.5"/>
          </feComponentTransfer>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));

  const auto* transfer =
      std::get_if<filter_primitive::ComponentTransfer>(&computed->filterGraph.nodes[0].primitive);
  ASSERT_NE(transfer, nullptr);
  EXPECT_THAT(transfer->funcB.tableValues, testing::ElementsAre(0.0, 1.0));
  EXPECT_DOUBLE_EQ(transfer->funcA.slope, 0.5);
}

// --- feMerge ---

TEST_F(FilterSystemTest, FeMerge) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feFlood flood-color="red" result="flood"/>
          <feMerge>
            <feMergeNode in="flood"/>
            <feMergeNode in="SourceGraphic"/>
          </feMerge>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(2));
}

TEST_F(FilterSystemTest, FeMergeNodeWithoutInUsesPrevious) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feMerge>
            <feMergeNode />
          </feMerge>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));
  ASSERT_THAT(computed->filterGraph.nodes[0].inputs, SizeIs(1));
  EXPECT_TRUE(std::holds_alternative<FilterInput::Previous>(
      computed->filterGraph.nodes[0].inputs[0].value));
}

// --- feDropShadow ---

TEST_F(FilterSystemTest, FeDropShadow) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feDropShadow dx="4" dy="4" stdDeviation="2"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

TEST_F(FilterSystemTest, FeDropShadowResolvesCssCurrentColorAndOpacity) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f" color="red">
          <feDropShadow dx="4" dy="5" stdDeviation="6"
                        style="flood-color: currentColor; flood-opacity: 0.4"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));

  const auto* shadow =
      std::get_if<filter_primitive::DropShadow>(&computed->filterGraph.nodes[0].primitive);
  ASSERT_NE(shadow, nullptr);
  EXPECT_EQ(shadow->floodColor, css::Color(css::RGBA(0xFF, 0, 0, 0xFF)));
  EXPECT_DOUBLE_EQ(shadow->floodOpacity, 0.4);
}

TEST_F(FilterSystemTest, FeDropShadowInvalidCssOverlayProducesWarning) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feDropShadow style="flood-color: bogus; flood-opacity: bogus"/>
        </filter>
      </defs>
    </svg>
  )");

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(document.registry(), warningSink);
  filterSystem.instantiateAllComputedComponents(document.registry(), warningSink);

  EXPECT_THAT(testing::PrintToString(warningSink.warnings()),
              testing::AllOf(testing::HasSubstr("Invalid color 'bogus'"),
                             testing::HasSubstr("Invalid alpha value")));
}

TEST_F(FilterSystemTest, LightingColorResolvesCssCurrentColor) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="diffuseFilter" color="blue">
          <feDiffuseLighting style="lighting-color: currentColor">
            <feDistantLight azimuth="10" elevation="20"/>
          </feDiffuseLighting>
        </filter>
        <filter id="specularFilter" color="lime">
          <feSpecularLighting style="lighting-color: currentColor">
            <fePointLight x="1" y="2" z="3"/>
          </feSpecularLighting>
        </filter>
      </defs>
    </svg>
  )");

  {
    auto element = document.querySelector("#diffuseFilter");
    ASSERT_TRUE(element.has_value());
    auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
    ASSERT_THAT(computed, NotNull());
    const auto* diffuse =
        std::get_if<filter_primitive::DiffuseLighting>(&computed->filterGraph.nodes[0].primitive);
    ASSERT_NE(diffuse, nullptr);
    EXPECT_EQ(diffuse->lightingColor, css::Color(css::RGBA(0, 0, 0xFF, 0xFF)));
  }

  {
    auto element = document.querySelector("#specularFilter");
    ASSERT_TRUE(element.has_value());
    auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
    ASSERT_THAT(computed, NotNull());
    const auto* specular =
        std::get_if<filter_primitive::SpecularLighting>(&computed->filterGraph.nodes[0].primitive);
    ASSERT_NE(specular, nullptr);
    EXPECT_EQ(specular->lightingColor, css::Color(css::RGBA(0, 0xFF, 0, 0xFF)));
  }
}

TEST_F(FilterSystemTest, LightingDefaultsAndInvalidCssOverlay) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="diffuseFilter" color-interpolation-filters="sRGB">
          <feDiffuseLighting style="lighting-color: bogus">
            <feDistantLight azimuth="10" elevation="20"/>
          </feDiffuseLighting>
        </filter>
        <filter id="specularFilter">
          <feSpecularLighting>
            <fePointLight x="1" y="2" z="3"/>
          </feSpecularLighting>
        </filter>
      </defs>
    </svg>
  )");

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(document.registry(), warningSink);
  filterSystem.instantiateAllComputedComponents(document.registry(), warningSink);

  {
    auto element = document.querySelector("#diffuseFilter");
    ASSERT_TRUE(element.has_value());
    auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
    ASSERT_THAT(computed, NotNull());
    EXPECT_EQ(computed->colorInterpolationFilters, ColorInterpolationFilters::SRGB);
    EXPECT_EQ(computed->filterGraph.colorInterpolationFilters, ColorInterpolationFilters::SRGB);
    const auto* diffuse =
        std::get_if<filter_primitive::DiffuseLighting>(&computed->filterGraph.nodes[0].primitive);
    ASSERT_NE(diffuse, nullptr);
    EXPECT_EQ(diffuse->lightingColor, css::Color(css::RGBA(0xFF, 0xFF, 0xFF, 0xFF)));
  }

  {
    auto element = document.querySelector("#specularFilter");
    ASSERT_TRUE(element.has_value());
    auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
    ASSERT_THAT(computed, NotNull());
    const auto* specular =
        std::get_if<filter_primitive::SpecularLighting>(&computed->filterGraph.nodes[0].primitive);
    ASSERT_NE(specular, nullptr);
    EXPECT_EQ(specular->lightingColor, css::Color(css::RGBA(0xFF, 0xFF, 0xFF, 0xFF)));
  }

  EXPECT_THAT(testing::PrintToString(warningSink.warnings()),
              testing::HasSubstr("Invalid color 'bogus'"));
}

TEST_F(FilterSystemTest, HrefWarningsForInvalidAndCircularReferences) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <rect id="notFilter" width="10" height="10"/>
        <filter id="missingRef" href="#doesNotExist">
          <feGaussianBlur stdDeviation="1"/>
        </filter>
        <filter id="wrongType" href="#notFilter">
          <feGaussianBlur stdDeviation="1"/>
        </filter>
        <filter id="cycleA" href="#cycleB">
          <feGaussianBlur stdDeviation="1"/>
        </filter>
        <filter id="cycleB" href="#cycleA"/>
      </defs>
    </svg>
  )");

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(document.registry(), warningSink);
  filterSystem.instantiateAllComputedComponents(document.registry(), warningSink);

  EXPECT_THAT(warningSink.warnings(), Not(IsEmpty()));
  EXPECT_THAT(warningSink.warnings()[0].reason,
              testing::AnyOf(testing::HasSubstr("failed to resolve"),
                             testing::HasSubstr("does not reference a <filter>"),
                             testing::HasSubstr("Circular filter inheritance detected")));
  EXPECT_THAT(testing::PrintToString(warningSink.warnings()),
              testing::AllOf(testing::HasSubstr("failed to resolve"),
                             testing::HasSubstr("does not reference a <filter>"),
                             testing::HasSubstr("Circular filter inheritance detected")));
}

TEST_F(FilterSystemTest, FilterHrefTraversalRespectsDepthLimit) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg"><defs>
      <filter id="base"><feFlood/></filter>
      <filter id="middle" href="#base"/>
      <filter id="deep" href="#middle"/>
    </defs></svg>
  )");
  auto& registry = document.registry();
  registry.ctx().emplace<ReferenceResolutionBudget>(
      ReferenceResolutionBudget::Limits{.maximumReferenceDepth = 1, .maximumHopsPerKind = 8});

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(registry, warningSink);
  auto middle = document.querySelector("#middle");
  auto deep = document.querySelector("#deep");
  ASSERT_TRUE(middle.has_value());
  ASSERT_TRUE(deep.has_value());
  filterSystem.createComputedFilter(middle->entityHandle(),
                                    middle->entityHandle().get<FilterComponent>(), warningSink);
  filterSystem.createComputedFilter(deep->entityHandle(),
                                    deep->entityHandle().get<FilterComponent>(), warningSink);

  const auto& budget = registry.ctx().get<ReferenceResolutionBudget>();
  EXPECT_EQ(budget.stats(ReferenceResolutionBudget::Kind::Filter).hops, 2u);
  EXPECT_TRUE(budget.stats(ReferenceResolutionBudget::Kind::Filter).rejected);
  EXPECT_THAT(testing::PrintToString(warningSink.warnings()),
              testing::HasSubstr("Filter inheritance resource limit exceeded"));
  EXPECT_TRUE(middle->entityHandle().all_of<ComputedFilterComponent>());
  EXPECT_FALSE(deep->entityHandle().all_of<ComputedFilterComponent>());
}

TEST_F(FilterSystemTest, FilterHrefTraversalSharesAggregateHopLimit) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg"><defs>
      <filter id="base"><feFlood/></filter>
      <filter id="first" href="#base"/>
      <filter id="second" href="#base"/>
    </defs></svg>
  )");
  auto& registry = document.registry();
  registry.ctx().emplace<ReferenceResolutionBudget>(
      ReferenceResolutionBudget::Limits{.maximumReferenceDepth = 8, .maximumHopsPerKind = 1});

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(registry, warningSink);
  auto first = document.querySelector("#first");
  auto second = document.querySelector("#second");
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  filterSystem.createComputedFilter(first->entityHandle(),
                                    first->entityHandle().get<FilterComponent>(), warningSink);
  filterSystem.createComputedFilter(second->entityHandle(),
                                    second->entityHandle().get<FilterComponent>(), warningSink);

  const auto& stats = registry.ctx().get<ReferenceResolutionBudget>().stats(
      ReferenceResolutionBudget::Kind::Filter);
  EXPECT_EQ(stats.hops, 1u);
  EXPECT_TRUE(stats.rejected);
  EXPECT_THAT(testing::PrintToString(warningSink.warnings()),
              testing::HasSubstr("Filter inheritance resource limit exceeded"));
  EXPECT_TRUE(first->entityHandle().all_of<ComputedFilterComponent>());
  EXPECT_FALSE(second->entityHandle().all_of<ComputedFilterComponent>());
}

TEST_F(FilterSystemTest, ComputedFilterStructuralReservationsReleaseFamilyBytes) {
  DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.computedFilterBytes = 64;
  familyLimits.maximumTotalRetainedBytes = 64;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(familyLimits);
  Registry registry;
  const Entity filter = registry.create();

  {
    ComputedFilterResourceBudget budget(family,
                                        ComputedFilterResourceBudget::Limits{.maximumBytes = 64});
    ASSERT_TRUE(budget.reserve(filter, 32));
    EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 32u);
    ASSERT_TRUE(budget.reserve(filter, 8));
    EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 8u);
    budget.release(filter);
    EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 0u);
    ASSERT_TRUE(budget.reserve(filter, 16));
  }
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 0u);
}

TEST_F(FilterSystemTest, SharedImageReservationFollowsSharedAllocationLifetime) {
  DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.computedFilterBytes = 64;
  familyLimits.maximumTotalRetainedBytes = 64;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(familyLimits);
  ComputedFilterResourceBudget budget(family,
                                      ComputedFilterResourceBudget::Limits{.maximumBytes = 64});
  Registry registry;
  const Entity source = registry.create();
  const std::vector<uint8_t> pixels(24, 0x7f);

  auto first = budget.shareImage(source, 1, pixels);
  auto second = budget.shareImage(source, 1, pixels);
  ASSERT_THAT(first, NotNull());
  ASSERT_THAT(second, NotNull());
  EXPECT_EQ(first.get(), second.get());
  EXPECT_EQ(budget.sharedImageMaterializations(), 1u);
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 24u);

  first.reset();
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 24u);
  second.reset();
  EXPECT_EQ(budget.retainedBytes(), 0u);
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 0u);

  ComputedFilterResourceBudget adoptedBudget(
      family, ComputedFilterResourceBudget::Limits{.maximumBytes = 3});
  EXPECT_EQ(adoptedBudget.adoptImage(std::vector<uint8_t>(4, 0xff)), nullptr);
  EXPECT_TRUE(adoptedBudget.rejected());
  EXPECT_EQ(adoptedBudget.sharedImageMaterializations(), 0u);
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 0u);
}

TEST_F(FilterSystemTest, SharedImageIdentityTracksInPlacePixelChanges) {
  auto family = std::make_shared<DocumentResourceFamilyBudget>();
  ComputedFilterResourceBudget budget(family);
  Registry registry;
  const Entity source = registry.create();
  LoadedImageComponent loaded(ImageResource{{0xff, 0, 0, 0xff}, 1, 1});

  auto first = budget.shareImage(source, loaded.revision(), loaded.image->data);
  ASSERT_THAT(first, NotNull());
  EXPECT_THAT(*first, ElementsAre(0xff, 0, 0, 0xff));

  loaded.image->data[0] = 0;
  loaded.image->data[1] = 0xff;
  loaded.markImageModified();
  auto second = budget.shareImage(source, loaded.revision(), loaded.image->data);
  ASSERT_THAT(second, NotNull());
  EXPECT_NE(first.get(), second.get());
  EXPECT_THAT(*first, ElementsAre(0xff, 0, 0, 0xff));
  EXPECT_THAT(*second, ElementsAre(0, 0xff, 0, 0xff));
  EXPECT_EQ(budget.sharedImageMaterializations(), 2u);
}

TEST_F(FilterSystemTest, SharedImageBudgetRejectsBeforeMaterializingPixels) {
  auto family = std::make_shared<DocumentResourceFamilyBudget>();
  ComputedFilterResourceBudget budget(family,
                                      ComputedFilterResourceBudget::Limits{.maximumBytes = 3});
  Registry registry;
  const Entity source = registry.create();
  const std::vector<uint8_t> pixels(4, 0xff);

  EXPECT_EQ(budget.shareImage(source, 1, pixels), nullptr);
  EXPECT_TRUE(budget.rejected());
  EXPECT_EQ(budget.sharedImageMaterializations(), 0u);
  EXPECT_EQ(budget.retainedBytes(), 0u);
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 0u);
}

TEST_F(FilterSystemTest, AdoptedImageKeepsFamilyReservationAfterBudgetDestruction) {
  DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.computedFilterBytes = 64;
  familyLimits.maximumTotalRetainedBytes = 64;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(familyLimits);
  std::shared_ptr<const std::vector<uint8_t>> pixels;

  {
    ComputedFilterResourceBudget budget(family,
                                        ComputedFilterResourceBudget::Limits{.maximumBytes = 64});
    pixels = budget.adoptImage(std::vector<uint8_t>(24, 0x7f));
    ASSERT_THAT(pixels, NotNull());
    EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 24u);
  }

  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 24u);
  pixels.reset();
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 0u);
}

TEST_F(FilterSystemTest, InheritedComputedFiltersShareOneAccountedImageAllocation) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg"><defs>
      <filter id="base"><feImage id="image" href="image.png"/></filter>
      <filter id="derived-a" href="#base"/>
      <filter id="derived-b" href="#base"/>
    </defs></svg>
  )");
  auto& registry = document.registry();
  auto imageElement = document.querySelector("#image");
  ASSERT_TRUE(imageElement.has_value());
  imageElement->entityHandle().emplace<LoadedImageComponent>(
      ImageResource{{0xff, 0, 0, 0xff}, 1, 1});

  DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.computedFilterBytes = 4096;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(familyLimits);
  registry.ctx().emplace<ComputedFilterResourceBudget>(
      family, ComputedFilterResourceBudget::Limits{.maximumBytes = 4096});

  ParseWarningSink sink = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(registry, sink);
  filterSystem.instantiateAllComputedComponents(registry, sink);

  const std::vector<std::string_view> selectors = {"#base", "#derived-a", "#derived-b"};
  const std::vector<uint8_t>* sharedPixels = nullptr;
  for (const std::string_view selector : selectors) {
    auto filter = document.querySelector(selector);
    ASSERT_TRUE(filter.has_value());
    const auto* computed = filter->entityHandle().try_get<ComputedFilterComponent>();
    ASSERT_THAT(computed, NotNull());
    ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));
    const auto* image =
        std::get_if<filter_primitive::Image>(&computed->filterGraph.nodes[0].primitive);
    ASSERT_THAT(image, NotNull());
    ASSERT_THAT(image->imageData, NotNull());
    if (sharedPixels == nullptr) {
      sharedPixels = image->imageData.get();
    }
    EXPECT_EQ(image->imageData.get(), sharedPixels);
  }

  auto& budget = registry.ctx().get<ComputedFilterResourceBudget>();
  EXPECT_EQ(budget.sharedImageMaterializations(), 1u);
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter),
            budget.retainedBytes());
  for (const std::string_view selector : selectors) {
    document.querySelector(selector)->entityHandle().remove<ComputedFilterComponent>();
  }
  EXPECT_EQ(budget.retainedBytes(), 0u);
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 0u);
}

TEST_F(FilterSystemTest, InheritedFilterFanoutDoesNotRescanSharedImagePixels) {
  constexpr std::size_t kDerivedFilterCount = 256;
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg"><defs>
    <filter id="base"><feImage id="image" href="image.png"/></filter>)";
  for (std::size_t i = 0; i < kDerivedFilterCount; ++i) {
    source += "<filter id='derived-" + std::to_string(i) + "' href='#base'/>";
  }
  source += "</defs></svg>";

  auto document = ParseSVG(source);
  auto imageElement = document.querySelector("#image");
  ASSERT_TRUE(imageElement.has_value());
  imageElement->entityHandle().emplace<LoadedImageComponent>(
      ImageResource{std::vector<uint8_t>(4096, 0x7f), 1, 1024});

  ParseWarningSink sink = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), sink);
  filterSystem.instantiateAllComputedComponents(document.registry(), sink);

  auto& budget = document.registry().ctx().get<ComputedFilterResourceBudget>();
  EXPECT_EQ(budget.sharedImageMaterializations(), 1u);
  EXPECT_EQ(budget.sharedImageComparedBytes(), 0u);
  EXPECT_FALSE(budget.rejected());
}

TEST_F(FilterSystemTest, DestroyingComputedComponentReleasesStructuralFamilyReservation) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg"><defs>
      <filter id="filter"><feFlood/></filter>
    </defs></svg>
  )");
  auto& registry = document.registry();
  auto family = std::make_shared<DocumentResourceFamilyBudget>();
  registry.ctx().emplace<ComputedFilterResourceBudget>(family);

  ParseWarningSink sink = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(registry, sink);
  filterSystem.instantiateAllComputedComponents(registry, sink);
  auto filter = document.querySelector("#filter");
  ASSERT_TRUE(filter.has_value());
  ASSERT_TRUE(filter->entityHandle().all_of<ComputedFilterComponent>());

  auto& budget = registry.ctx().get<ComputedFilterResourceBudget>();
  ASSERT_GT(budget.retainedBytes(), 0u);
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter),
            budget.retainedBytes());
  filter->entityHandle().remove<ComputedFilterComponent>();
  EXPECT_EQ(budget.retainedBytes(), 0u);
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedFilter), 0u);
}

TEST_F(FilterSystemTest, FeImageUsesLoadedSvgSubDocument) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feImage id="img" href="external.svg"/>
        </filter>
      </defs>
    </svg>
  )");

  auto imageElement = document.querySelector("#img");
  ASSERT_TRUE(imageElement.has_value());
  imageElement->entityHandle().emplace<LoadedSVGImageComponent>(SVGDocument().handle());

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), disabledSink);
  filterSystem.instantiateAllComputedComponents(document.registry(), disabledSink);

  auto filterElement = document.querySelector("#f");
  ASSERT_TRUE(filterElement.has_value());
  auto* computed = filterElement->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));

  auto* imageNode = std::get_if<filter_primitive::Image>(&computed->filterGraph.nodes[0].primitive);
  ASSERT_THAT(imageNode, NotNull());
  EXPECT_TRUE(imageNode->svgSubDocument);
  EXPECT_FALSE(imageNode->hasImageData());
}

TEST_F(FilterSystemTest, FeImageCarriesImageRendering) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feImage href="#rectRef" image-rendering="pixelated"/>
        </filter>
        <rect id="rectRef" width="10" height="10"/>
      </defs>
    </svg>
  )");

  auto filterElement = document.querySelector("#f");
  ASSERT_TRUE(filterElement.has_value());
  const auto* computed = filterElement->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  const auto* imageNode =
      std::get_if<filter_primitive::Image>(&computed->filterGraph.nodes[0].primitive);
  ASSERT_THAT(imageNode, NotNull());
  EXPECT_EQ(imageNode->imageRendering, ImageRendering::Pixelated);
}

TEST_F(FilterSystemTest, FeImageUsesLoadedRasterAndFragmentReference) {
  {
    auto document = ParseSVG(R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
        <defs>
          <filter id="f">
            <feImage id="img" href="external.png"/>
          </filter>
        </defs>
      </svg>
    )");

    auto imageElement = document.querySelector("#img");
    ASSERT_TRUE(imageElement.has_value());
    LoadedImageComponent loaded;
    loaded.image = ImageResource{{0xFF, 0x00, 0x00, 0xFF}, 1, 1};
    imageElement->entityHandle().emplace<LoadedImageComponent>(std::move(loaded));

    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    StyleSystem().computeAllStyles(document.registry(), disabledSink);
    filterSystem.instantiateAllComputedComponents(document.registry(), disabledSink);

    auto filterElement = document.querySelector("#f");
    ASSERT_TRUE(filterElement.has_value());
    auto* computed = filterElement->entityHandle().try_get<ComputedFilterComponent>();
    ASSERT_THAT(computed, NotNull());
    auto* imageNode =
        std::get_if<filter_primitive::Image>(&computed->filterGraph.nodes[0].primitive);
    ASSERT_THAT(imageNode, NotNull());
    ASSERT_THAT(imageNode->imageData, NotNull());
    EXPECT_THAT(*imageNode->imageData, testing::ElementsAre(0xFF, 0x00, 0x00, 0xFF));
    EXPECT_EQ(imageNode->imageWidth, 1);
    EXPECT_EQ(imageNode->imageHeight, 1);
  }

  {
    auto document = ParseAndComputeFilters(R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
        <defs>
          <filter id="f">
            <feImage href="#rectRef"/>
          </filter>
          <rect id="rectRef" width="10" height="10"/>
        </defs>
      </svg>
    )");

    auto filterElement = document.querySelector("#f");
    ASSERT_TRUE(filterElement.has_value());
    auto* computed = filterElement->entityHandle().try_get<ComputedFilterComponent>();
    ASSERT_THAT(computed, NotNull());
    auto* imageNode =
        std::get_if<filter_primitive::Image>(&computed->filterGraph.nodes[0].primitive);
    ASSERT_THAT(imageNode, NotNull());
    EXPECT_TRUE(imageNode->isFragmentReference);
    EXPECT_EQ(imageNode->fragmentId, "rectRef");
  }
}

// --- feMorphology ---

TEST_F(FilterSystemTest, FeMorphology) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feMorphology operator="dilate" radius="2"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

// --- feTurbulence ---

TEST_F(FilterSystemTest, FeTurbulence) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feTurbulence type="fractalNoise" baseFrequency="0.05" numOctaves="2"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

// --- feTile ---

TEST_F(FilterSystemTest, FeTile) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feTile/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

// --- feConvolveMatrix ---

TEST_F(FilterSystemTest, FeConvolveMatrix) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feConvolveMatrix order="3" kernelMatrix="0 -1 0 -1 5 -1 0 -1 0"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

// --- feDisplacementMap ---

TEST_F(FilterSystemTest, FeDisplacementMap) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feTurbulence type="turbulence" baseFrequency="0.05" result="noise"/>
          <feDisplacementMap in="SourceGraphic" in2="noise" scale="20"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(2));
}

// --- feDiffuseLighting ---

TEST_F(FilterSystemTest, FeDiffuseLighting) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feDiffuseLighting surfaceScale="5" diffuseConstant="1">
            <fePointLight x="50" y="50" z="100"/>
          </feDiffuseLighting>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

// --- feSpecularLighting ---

TEST_F(FilterSystemTest, FeSpecularLighting) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feSpecularLighting surfaceScale="5" specularConstant="1" specularExponent="20">
            <feDistantLight azimuth="45" elevation="55"/>
          </feSpecularLighting>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

TEST_F(FilterSystemTest, EmptyFilterReplacesStaleComputedPrimitives) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f" x="-20%" width="140%"/>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  element->entityHandle().emplace<ComputedFilterComponent>().filterGraph.nodes.emplace_back();

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), disabledSink);
  filterSystem.instantiateAllComputedComponents(document.registry(), disabledSink);

  const auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_TRUE(computed->filterGraph.empty());
}

// --- Empty filter ---

TEST_F(FilterSystemTest, EmptyFilterPreservesComputedRegion) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f" x="-20%" width="140%"/>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_TRUE(computed->filterGraph.empty());
  EXPECT_EQ(computed->x, Lengthd(-20.0, Lengthd::Unit::Percent));
  EXPECT_EQ(computed->width, Lengthd(140.0, Lengthd::Unit::Percent));
}

// --- Filter chain (multiple primitives) ---

TEST_F(FilterSystemTest, FilterChainMultiplePrimitives) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f">
          <feGaussianBlur stdDeviation="3" result="blur"/>
          <feOffset in="blur" dx="5" dy="5" result="offset"/>
          <feMerge>
            <feMergeNode in="offset"/>
            <feMergeNode in="SourceGraphic"/>
          </feMerge>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(3));
}

// --- Primitive count limit ---

/// Matches a diagnostic whose reason is exactly \p reason.
testing::Matcher<const ParseDiagnostic&> WarningReason(std::string_view reason) {
  return testing::Field(&ParseDiagnostic::reason, testing::Eq(RcString(reason)));
}

/// A document whose filter `f` holds \p offsets one-pixel feOffset primitives, then \p blurs
/// feGaussianBlur primitives.
std::string PrimitiveCountDocument(std::size_t offsets, std::size_t blurs) {
  std::string markup = R"(<svg xmlns="http://www.w3.org/2000/svg"><defs><filter id="f">)";
  for (std::size_t i = 0; i < offsets; ++i) {
    markup += R"(<feOffset dx="1"/>)";
  }
  for (std::size_t i = 0; i < blurs; ++i) {
    markup += R"(<feGaussianBlur stdDeviation="1"/>)";
  }
  return markup + "</filter></defs></svg>";
}

TEST_F(FilterSystemTest, FilterAtPrimitiveLimitRetainsEveryPrimitive) {
  ASSERT_EQ(kMaximumFilterGraphNodes, 32u);
  auto document = ParseSVG(PrimitiveCountDocument(31, 1));
  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(document.registry(), warningSink);
  filterSystem.instantiateAllComputedComponents(document.registry(), warningSink);

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  const auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  ASSERT_THAT(computed->filterGraph.nodes, SizeIs(32));
  EXPECT_THAT(computed->filterGraph.nodes.back().primitive,
              testing::VariantWith<filter_primitive::GaussianBlur>(testing::AllOf(
                  testing::Field(&filter_primitive::GaussianBlur::stdDeviationX, 1.0),
                  testing::Field(&filter_primitive::GaussianBlur::stdDeviationY, 1.0))));
  EXPECT_THAT(warningSink.warnings(), IsEmpty());
}

// A filter with more primitives than the limit is rejected as a whole, never truncated to its
// first primitives, so the element referencing it is not rendered.
TEST_F(FilterSystemTest, FilterOverPrimitiveLimitIsRejectedWithoutTruncation) {
  for (const auto& [offsets, blurs] :
       {std::pair<std::size_t, std::size_t>{32, 1}, {33, 0}, {4096, 0}}) {
    SCOPED_TRACE(testing::Message() << offsets << " offsets, " << blurs << " blurs");
    auto document = ParseSVG(PrimitiveCountDocument(offsets, blurs));
    ParseWarningSink warningSink;
    StyleSystem().computeAllStyles(document.registry(), warningSink);
    filterSystem.instantiateAllComputedComponents(document.registry(), warningSink);

    auto element = document.querySelector("#f");
    ASSERT_TRUE(element.has_value());
    EXPECT_THAT(element->entityHandle().try_get<ComputedFilterComponent>(), testing::IsNull());
    EXPECT_THAT(warningSink.warnings(),
                ElementsAre(WarningReason("Filter primitive limit exceeded in filter \"f\"")));
  }
}

/// Parses \p markup inside an `<svg>` root, computes styles and filters, and returns the warnings.
std::vector<ParseDiagnostic> ComputeFilterWarnings(FilterSystem& filterSystem,
                                                   SVGDocument& document) {
  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(document.registry(), warningSink);
  filterSystem.instantiateAllComputedComponents(document.registry(), warningSink);
  return warningSink.warnings();
}

/// The computed filter of the element with \p id, or null when it has none.
const ComputedFilterComponent* ComputedFilterFor(SVGDocument& document, std::string_view id) {
  auto element = document.querySelector("#" + std::string(id));
  EXPECT_TRUE(element.has_value()) << id;
  return element ? element->entityHandle().try_get<ComputedFilterComponent>() : nullptr;
}

/// Repeats \p item \p count times.
std::string Repeat(std::string_view item, std::size_t count) {
  std::string result;
  for (std::size_t i = 0; i < count; ++i) {
    result += item;
  }
  return result;
}

// Only kept primitives count toward the limit: description, comment, unknown and foreign-namespace
// children do not.
TEST_F(FilterSystemTest, PrimitiveLimitCountsOnlyKeptPrimitives) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:x="urn:other">
    <defs><filter id="f">)" +
                           Repeat(R"(<feOffset dx="1"/>)", 32) +
                           R"(<desc>d</desc><!-- c --><unknown/><x:feOffset dx="1"/>
    </filter></defs></svg>)");
  EXPECT_THAT(ComputeFilterWarnings(filterSystem, document), IsEmpty());
  const ComputedFilterComponent* computed = ComputedFilterFor(document, "f");
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(32));
}

// A filter inheriting an over-limit primitive list through href is refused like its source.
TEST_F(FilterSystemTest, PrimitiveLimitAppliesToInheritedPrimitives) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><defs>
    <filter id="base">)" + Repeat(R"(<feOffset dx="1"/>)", 33) +
                           R"(</filter><filter id="derived" href="#base"/></defs></svg>)");
  EXPECT_THAT(ComputeFilterWarnings(filterSystem, document),
              testing::UnorderedElementsAre(
                  WarningReason("Filter primitive limit exceeded in filter \"base\""),
                  WarningReason("Filter primitive limit exceeded in filter \"derived\"")));
  EXPECT_THAT(ComputedFilterFor(document, "base"), testing::IsNull());
  EXPECT_THAT(ComputedFilterFor(document, "derived"), testing::IsNull());
}

// The limit is checked before the 33rd primitive is built, so an feImage there neither copies its
// pixels nor trips the document's sticky image budget rejection.
TEST_F(FilterSystemTest, PrimitiveLimitRejectsBeforeBuildingTheExtraPrimitive) {
  for (const std::uint64_t maximumBytes : {std::uint64_t{3}, std::uint64_t{4096}}) {
    SCOPED_TRACE(maximumBytes);
    auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><defs><filter id="f">)" +
                             Repeat(R"(<feOffset dx="1"/>)", 32) +
                             R"(<feImage id="image" href="image.png"/></filter></defs></svg>)");
    auto& registry = document.registry();
    document.querySelector("#image")->entityHandle().emplace<LoadedImageComponent>(
        ImageResource{{0xff, 0, 0, 0xff}, 1, 1});
    registry.ctx().emplace<ComputedFilterResourceBudget>(
        std::make_shared<DocumentResourceFamilyBudget>(),
        ComputedFilterResourceBudget::Limits{.maximumBytes = maximumBytes});

    EXPECT_THAT(ComputeFilterWarnings(filterSystem, document),
                ElementsAre(WarningReason("Filter primitive limit exceeded in filter \"f\"")));
    EXPECT_THAT(ComputedFilterFor(document, "f"), testing::IsNull());
    const auto& budget = registry.ctx().get<ComputedFilterResourceBudget>();
    EXPECT_EQ(budget.sharedImageMaterializations(), 0u);
    EXPECT_FALSE(budget.rejected());
  }
}

// --- Per-primitive resource limits ---

/// A document whose filter `f` holds \p primitive.
std::string SinglePrimitiveDocument(std::string_view primitive) {
  return std::string(R"(<svg xmlns="http://www.w3.org/2000/svg"><defs><filter id="f">)") +
         std::string(primitive) + "</filter></defs></svg>";
}

TEST_F(FilterSystemTest, MergeInputLimitKeepsEveryInputAtTheLimit) {
  auto document =
      ParseSVG(SinglePrimitiveDocument("<feMerge>" + Repeat("<feMergeNode/>", 15) +
                                       R"(<feMergeNode in="SourceGraphic"/></feMerge>)"));
  EXPECT_THAT(ComputeFilterWarnings(filterSystem, document), IsEmpty());
  const ComputedFilterComponent* computed = ComputedFilterFor(document, "f");
  ASSERT_THAT(computed, NotNull());
  ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));
  const auto& inputs = computed->filterGraph.nodes[0].inputs;
  ASSERT_THAT(inputs, SizeIs(16));
  EXPECT_THAT(inputs.back().value,
              testing::VariantWith<FilterStandardInput>(FilterStandardInput::SourceGraphic));
}

TEST_F(FilterSystemTest, MergeInputLimitRejectsTheFilterOverTheLimit) {
  auto document =
      ParseSVG(SinglePrimitiveDocument("<feMerge>" + Repeat("<feMergeNode/>", 16) +
                                       R"(<feMergeNode in="SourceGraphic"/></feMerge>)"));
  EXPECT_THAT(ComputeFilterWarnings(filterSystem, document),
              ElementsAre(WarningReason("Filter merge input limit exceeded in filter \"f\"")));
  EXPECT_THAT(ComputedFilterFor(document, "f"), testing::IsNull());
}

/// An feComponentTransfer whose red channel is a table of \p count zeros.
std::string TransferTablePrimitive(std::size_t count) {
  std::string values;
  for (std::size_t i = 0; i < count; ++i) {
    values += i == 0 ? "0" : " 0";
  }
  return R"(<feComponentTransfer><feFuncR type="table" tableValues=")" + values +
         R"("/></feComponentTransfer>)";
}

TEST_F(FilterSystemTest, TransferTableLimitKeepsTheTableAtTheLimit) {
  auto document = ParseSVG(SinglePrimitiveDocument(TransferTablePrimitive(1024)));
  EXPECT_THAT(ComputeFilterWarnings(filterSystem, document), IsEmpty());
  const ComputedFilterComponent* computed = ComputedFilterFor(document, "f");
  ASSERT_THAT(computed, NotNull());
  ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));
  const auto* transfer =
      std::get_if<filter_primitive::ComponentTransfer>(&computed->filterGraph.nodes[0].primitive);
  ASSERT_THAT(transfer, NotNull());
  EXPECT_THAT(transfer->funcR.tableValues, SizeIs(1024));
}

TEST_F(FilterSystemTest, TransferTableLimitRejectsTheFilterOverTheLimit) {
  auto document = ParseSVG(SinglePrimitiveDocument(TransferTablePrimitive(1025)));
  EXPECT_THAT(ComputeFilterWarnings(filterSystem, document),
              ElementsAre(WarningReason("Filter transfer table limit exceeded in filter \"f\"")));
  EXPECT_THAT(ComputedFilterFor(document, "f"), testing::IsNull());
}

/// An feConvolveMatrix with \p order and a kernel of \p values values: a one, then zeros.
std::string ConvolvePrimitive(std::string_view order, std::size_t values) {
  std::string kernel;
  for (std::size_t i = 0; i < values; ++i) {
    kernel += i == 0 ? "1" : " 0";
  }
  return R"(<feConvolveMatrix order=")" + std::string(order) + R"(" kernelMatrix=")" + kernel +
         R"("/>)";
}

TEST_F(FilterSystemTest, ConvolveLimitKeepsTheKernelAtTheLimit) {
  auto document = ParseSVG(SinglePrimitiveDocument(ConvolvePrimitive("64", 4096)));
  EXPECT_THAT(ComputeFilterWarnings(filterSystem, document), IsEmpty());
  const ComputedFilterComponent* computed = ComputedFilterFor(document, "f");
  ASSERT_THAT(computed, NotNull());
  ASSERT_THAT(computed->filterGraph.nodes, SizeIs(1));
  const auto* convolve =
      std::get_if<filter_primitive::ConvolveMatrix>(&computed->filterGraph.nodes[0].primitive);
  ASSERT_THAT(convolve, NotNull());
  EXPECT_EQ(convolve->orderX, 64);
  EXPECT_THAT(convolve->kernelMatrix, SizeIs(4096));
}

TEST_F(FilterSystemTest, ConvolveLimitRejectsTheFilterOverTheLimit) {
  for (const auto& [order, values] :
       {std::pair<std::string_view, std::size_t>{"64", 4097}, {"65", 4225}, {"3 65", 195}}) {
    SCOPED_TRACE(testing::Message() << order << ", " << values << " values");
    auto document = ParseSVG(SinglePrimitiveDocument(ConvolvePrimitive(order, values)));
    EXPECT_THAT(
        ComputeFilterWarnings(filterSystem, document),
        ElementsAre(WarningReason("Filter convolution kernel limit exceeded in filter \"f\"")));
    EXPECT_THAT(ComputedFilterFor(document, "f"), testing::IsNull());
  }
}

// A wrong kernel value count within the limits is a parameter error, handled when the filter
// runs, not a resource limit: the filter is kept.
TEST_F(FilterSystemTest, ConvolveWithWrongValueCountWithinLimitsIsKept) {
  auto document = ParseSVG(SinglePrimitiveDocument(ConvolvePrimitive("3", 8)));
  EXPECT_THAT(ComputeFilterWarnings(filterSystem, document), IsEmpty());
  const ComputedFilterComponent* computed = ComputedFilterFor(document, "f");
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->filterGraph.nodes, SizeIs(1));
}

// --- Filter attributes ---

TEST_F(FilterSystemTest, FilterCustomAttributes) {
  auto document = ParseAndComputeFilters(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f" x="-20%" y="-20%" width="140%" height="140%"
                filterUnits="objectBoundingBox" primitiveUnits="userSpaceOnUse">
          <feGaussianBlur stdDeviation="2"/>
        </filter>
      </defs>
    </svg>
  )");

  auto element = document.querySelector("#f");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_EQ(computed->filterUnits, FilterUnits::ObjectBoundingBox);
  EXPECT_EQ(computed->primitiveUnits, PrimitiveUnits::UserSpaceOnUse);
}

// --- `in2` defaulting ---

// Every primitive with an `in2` attribute defaults it the same way `in` defaults: to the
// preceding primitive's result, which is SourceGraphic only for the first primitive in the
// filter. The graph carries that as a second input holding Previous, so an executor never has to
// guess what an absent second input meant.
TEST_F(FilterSystemTest, UnspecifiedIn2IsThePreviousResult) {
  for (const std::string_view primitive :
       {"<feComposite in=\"SourceGraphic\" operator=\"in\"/>",
        "<feBlend in=\"SourceGraphic\" mode=\"multiply\"/>",
        "<feDisplacementMap in=\"SourceGraphic\" scale=\"4\"/>"}) {
    SCOPED_TRACE(primitive);

    auto document = ParseAndComputeFilters(std::string(R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
        <defs>
          <filter id="f">
            <feFlood flood-color="red"/>
            )") + std::string(primitive) + R"(
          </filter>
        </defs>
      </svg>
    )");

    auto element = document.querySelector("#f");
    ASSERT_TRUE(element.has_value());
    auto* computed = element->entityHandle().try_get<ComputedFilterComponent>();
    ASSERT_THAT(computed, NotNull());
    ASSERT_THAT(computed->filterGraph.nodes, SizeIs(2));

    const FilterNode& node = computed->filterGraph.nodes[1];
    ASSERT_THAT(node.inputs, SizeIs(2));
    EXPECT_TRUE(std::holds_alternative<FilterStandardInput>(node.inputs[0].value));
    EXPECT_TRUE(std::holds_alternative<FilterInput::Previous>(node.inputs[1].value));
  }
}

namespace {

struct FilterBudgetProbeRatios {
  double structuralProbesPerFilter = 0;
  double sharedImageProbesPerFilter = 0;
};

std::ostream& operator<<(std::ostream& os, const FilterBudgetProbeRatios& ratios) {
  return os << "{structuralProbesPerFilter=" << ratios.structuralProbesPerFilter
            << ", sharedImageProbesPerFilter=" << ratios.sharedImageProbesPerFilter << "}";
}

}  // namespace

TEST_F(FilterSystemTest, PerFilterBudgetLookupsDoNotGrowWithTheDocument) {
  constexpr double kMaximumProbesPerFilter = 8.0;
  for (const int filterCount : {500, 2000}) {
    SCOPED_TRACE(testing::Message() << filterCount << " filters");
    std::string source = "<svg xmlns=\"http://www.w3.org/2000/svg\"><defs>";
    for (int i = 0; i < filterCount; ++i) {
      source += "<filter id=\"f" + std::to_string(i) + "\"><feFlood flood-color=\"red\"/></filter>";
    }
    source += "</defs></svg>";

    auto document = ParseAndComputeFilters(source);
    auto& registry = document.registry();
    const auto& budget = registry.ctx().get<ComputedFilterResourceBudget>();
    EXPECT_THAT(budget.rejected(), testing::IsFalse());

    std::vector<Entity> filterEntities;
    filterEntities.reserve(static_cast<std::size_t>(filterCount));
    for (const Entity entity : registry.view<ComputedFilterComponent>()) {
      filterEntities.push_back(entity);
    }
    ASSERT_THAT(filterEntities, SizeIs(static_cast<std::size_t>(filterCount)));
    for (const Entity entity : filterEntities) {
      registry.remove<ComputedFilterComponent>(entity);
    }
    EXPECT_EQ(budget.retainedBytes(), 0u);

    ComputedFilterResourceBudget imageBudget;
    Registry imageRegistry;
    const std::vector<std::uint8_t> pixels{0xff, 0, 0, 0xff};
    std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> retainedImages;
    retainedImages.reserve(static_cast<std::size_t>(filterCount));
    for (int i = 0; i < filterCount; ++i) {
      const Entity sourceEntity = imageRegistry.create();
      retainedImages.push_back(imageBudget.shareImage(sourceEntity, 1, pixels));
      ASSERT_TRUE(imageBudget.reserve(sourceEntity, 64));
    }

    const FilterBudgetProbeRatios ratios{
        .structuralProbesPerFilter =
            static_cast<double>(budget.lookupProbesForTesting()) / static_cast<double>(filterCount),
        .sharedImageProbesPerFilter = static_cast<double>(imageBudget.lookupProbesForTesting()) /
                                      static_cast<double>(filterCount),
    };
    const std::string prefix = "filters_" + std::to_string(filterCount) + "_";
    RecordProperty(prefix + "structuralProbesPerFilter",
                   std::to_string(ratios.structuralProbesPerFilter));
    RecordProperty(prefix + "sharedImageProbesPerFilter",
                   std::to_string(ratios.sharedImageProbesPerFilter));
    EXPECT_THAT(ratios, AllOf(testing::Field("structuralProbesPerFilter",
                                             &FilterBudgetProbeRatios::structuralProbesPerFilter,
                                             testing::Le(kMaximumProbesPerFilter)),
                              testing::Field("sharedImageProbesPerFilter",
                                             &FilterBudgetProbeRatios::sharedImageProbesPerFilter,
                                             testing::Le(kMaximumProbesPerFilter))));
  }
}

}  // namespace donner::svg::components
