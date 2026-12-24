#include "donner/editor/MotionAuthoring.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <string_view>
#include <vector>

#include "donner/editor/EditorApp.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/graph/Reference.h"

namespace donner::editor {
namespace {

using testing::ElementsAre;
using testing::IsTrue;
using testing::Ne;
using testing::SizeIs;

TEST(MotionAuthoringTest, DrawingChoicesNameTheIdsOfTheirElements) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <defs><g id="cel"/><symbol id="a%20b"/><g id="a b"/></defs>
      <use id="target" href="#cel"/></svg>)svg";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kSource), IsTrue());
  svg::SVGDocument& document = app.document().document();
  const auto target = document.querySelector("use");
  ASSERT_THAT(target, Ne(std::nullopt));

  const std::vector<MotionLayer> layers = CollectMotionLayers(document, target);
  ASSERT_THAT(layers, SizeIs(1));
  EXPECT_THAT(layers.front().availableDrawings, ElementsAre("#cel", "#a%2520b", "#a b"));
}

TEST(MotionAuthoringTest, DrawingReferencesMayHaveSpacesAround) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <defs><g id="cel"/></defs>
      <use href=" #cel "/></svg>)svg";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kSource), IsTrue());
  const auto target = app.document().document().querySelector("use");
  ASSERT_THAT(target, Ne(std::nullopt));
  EXPECT_THAT(SnapshotMotionLayer(*target).keys,
              testing::Optional(ElementsAre(
                  testing::Pair(0, testing::Field("ref", &MotionPose::ref, testing::Eq("#cel"))))));
}

TEST(MotionAuthoringTest, DrawingKeysMayHaveSpacesAround) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <defs><g id="cel"/><g id="other"/></defs>
      <use href="#cel"><animate data-donner-motion="drawing" attributeName="href" dur="2s"
          calcMode="discrete" fill="freeze" values="#cel; #other" keyTimes="0;0.5"/></use>
      </svg>)svg";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kSource), IsTrue());
  const auto target = app.document().document().querySelector("use");
  ASSERT_THAT(target, Ne(std::nullopt));
  const auto refIs = [](const char* ref) {
    return testing::Pair(testing::_, testing::Field("ref", &MotionPose::ref, testing::Eq(ref)));
  };
  EXPECT_THAT(SnapshotMotionLayer(*target).keys,
              testing::Optional(ElementsAre(refIs("#cel"), refIs("#other"))));
}

}  // namespace
}  // namespace donner::editor
