/// @file
/// The scheduler that `RendererOptions` select, and the output being the same with each. Cases that
/// use the process-wide default scheduler run in a child process of their own and report through
/// the exit status. The test also runs with threading compiled out
/// (`ci_no_threads_renderer_options_tests`), where every option renders serially.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/ThreadingConfig.h"
#include "donner/base/tasks/DefaultTaskScheduler.h"
#include "donner/base/tasks/TaskScheduler.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/style/StyleCascadeMetrics.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererTinySkia.h"

namespace donner::svg {
namespace {

/// Ends the child with a named failure when \p condition is false.
void Require(bool condition, const char* what) {
  if (!condition) {
    std::fprintf(stderr, "requirement failed: %s\n", what);
    std::fflush(stderr);
    std::_Exit(1);
  }
}

/// A document wide enough for the scheduled style pass, with class rules that give the rects
/// different fills, so a style difference changes pixels.
std::string WideStyledDocument() {
  std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='34'><style>"
      ".a{fill:#c03}.b{fill:#3c0;opacity:0.5}rect.c{fill:#03c}</style>";
  static constexpr const char* kClasses[] = {"a", "b", "c"};
  for (int i = 0; i < 1088; ++i) {
    source += "<rect class='" + std::string(kClasses[i % 3]) + "' x='" + std::to_string(i % 64) +
              "' y='" + std::to_string(i / 64 * 2) + "' width='1' height='2'/>";
  }
  return source + "</svg>";
}

SVGDocument ParseDocument() {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto result = parser::SVGParser::ParseSVG(WideStyledDocument(), warnings);
  Require(!result.hasError(), "the fixture parses");
  return std::move(result.result());
}

/// The pixels and the scheduled-pass count of one draw of the fixture.
struct Frame {
  RendererBitmap bitmap;
  std::uint64_t scheduledPasses = 0;
};

Frame Draw(RendererInterface& renderer) {
  SVGDocument document = ParseDocument();
  renderer.draw(document);
  return Frame{renderer.takeSnapshot(),
               document.registry().ctx().get<components::StyleCascadeMetrics>().scheduledPasses};
}

/// The fixture drawn serially, as the reference for every other mode.
RendererBitmap SerialReference() {
  Renderer serial(RendererOptions{.threading = RendererThreading::Serial});
  Frame frame = Draw(serial);
  Require(frame.scheduledPasses == 0, "the serial reference prepares serially");
  Require(!frame.bitmap.empty(), "the serial reference renders");
  return std::move(frame.bitmap);
}

/// Whether the default scheduler exists, observed by trying to configure it: configuration is
/// refused once it does. Before then it stores \p workerCount again, the count the case set up.
bool DefaultSchedulerExists(std::size_t workerCount) {
  return !tasks::ConfigureDefaultTaskScheduler({.workerCount = workerCount});
}

class RendererOptionsTest : public testing::Test {
protected:
  void SetUp() override { GTEST_FLAG_SET(death_test_style, "threadsafe"); }
};

void CheckDefaultRendererScheduler() {
  Require(tasks::ConfigureDefaultTaskScheduler({.workerCount = 2}), "configuration stored");
  const RendererBitmap reference = SerialReference();
  Require(!DefaultSchedulerExists(2), "a serial renderer leaves the default scheduler alone");
  Renderer renderer;
  // With threading compiled out the renderer never needs the default scheduler.
  Require(DefaultSchedulerExists(2) == kThreadingEnabled,
          "the renderer creates the default scheduler when threading is compiled in");
  Require(static_cast<bool>(renderer.preparationScheduler()) == kThreadingEnabled,
          "the renderer prepares on a scheduler when threading is compiled in");
  if (kThreadingEnabled) {
    Require(tasks::DefaultTaskScheduler().workerCount() == 2, "the configured workers");
  }
  const Frame frame = Draw(renderer);
  Require((frame.scheduledPasses > 0) == kThreadingEnabled,
          "the default scheduler ran the style pass");
  editor::tests::CompareBitmapToBitmap(frame.bitmap, reference, "default_scheduler_matches",
                                       editor::tests::PixelmatchIdentityParams());
  Require(!testing::Test::HasFailure(), "the output matches serial rendering");
}

TEST_F(RendererOptionsTest, DefaultOptionsUseTheDefaultScheduler) {
  EXPECT_EXIT(
      {
        CheckDefaultRendererScheduler();
        tasks::ShutdownDefaultTaskScheduler();
        std::exit(0);
      },
      testing::ExitedWithCode(0), "");
}

void CheckExplicitRendererScheduler() {
  const RendererBitmap reference = SerialReference();
  tasks::TaskScheduler scheduler({.workerCount = 2});
  Renderer renderer(RendererOptions{.scheduler = &scheduler});
  const Frame frame = Draw(renderer);
  Require(!DefaultSchedulerExists(1), "the default scheduler is not created");
  Require((frame.scheduledPasses > 0) == kThreadingEnabled,
          "the caller's scheduler ran the style pass");
  editor::tests::CompareBitmapToBitmap(frame.bitmap, reference, "explicit_scheduler_matches",
                                       editor::tests::PixelmatchIdentityParams());
  Require(!testing::Test::HasFailure(), "the output matches serial rendering");
}

TEST_F(RendererOptionsTest, ExplicitSchedulerIsUsedInsteadOfTheDefault) {
  EXPECT_EXIT(
      {
        CheckExplicitRendererScheduler();
        std::exit(0);
      },
      testing::ExitedWithCode(0), "");
}

TEST_F(RendererOptionsTest, SerialOptionUsesNoScheduler) {
  EXPECT_EXIT(
      {
        Renderer renderer(RendererOptions{.threading = RendererThreading::Serial});
        Require(!renderer.preparationScheduler(), "no preparation scheduler");
        const Frame frame = Draw(renderer);
        Require(frame.scheduledPasses == 0, "the style pass ran serially");
        Require(!frame.bitmap.empty(), "the document rendered");
        Require(!DefaultSchedulerExists(1), "the default scheduler is not created");
        std::exit(0);
      },
      testing::ExitedWithCode(0), "");
}

TEST_F(RendererOptionsTest, ZeroWorkerDefaultSchedulerRendersSerially) {
  EXPECT_EXIT(
      {
        const RendererBitmap reference = SerialReference();
        Require(tasks::ConfigureDefaultTaskScheduler({.workerCount = 0}), "configuration stored");
        Renderer renderer;
        const Frame frame = Draw(renderer);
        Require(tasks::DefaultTaskScheduler().workerCount() == 0, "no worker started");
        Require(frame.scheduledPasses == 0, "the style pass ran serially");
        editor::tests::CompareBitmapToBitmap(frame.bitmap, reference, "zero_worker_matches",
                                             editor::tests::PixelmatchIdentityParams());
        Require(!testing::Test::HasFailure(), "the output matches serial rendering");
        std::exit(0);
      },
      testing::ExitedWithCode(0), "");
}

/// Draws with backends built directly with no scheduler, then checks they prepared serially and
/// left the default scheduler uncreated.
void DirectBackendWithoutASchedulerScenario() {
  Require(tasks::ConfigureDefaultTaskScheduler({.workerCount = 2}), "configuration stored");
  RendererTinySkia fromOptions{RendererOptions{}};
  RendererTinySkia fromVerbose(/*verbose=*/false);
  for (RendererTinySkia* backend : {&fromOptions, &fromVerbose}) {
    Require(!backend->preparationScheduler(), "no preparation scheduler");
    const Frame frame = Draw(*backend);
    Require(frame.scheduledPasses == 0, "the style pass ran serially");
    Require(!frame.bitmap.empty(), "the document rendered");
  }
  Require(!DefaultSchedulerExists(2), "the default scheduler is not created");
  std::exit(0);
}

// The rule's other side: a backend constructed directly uses only the scheduler it is given.
TEST_F(RendererOptionsTest, DirectBackendWithoutASchedulerPreparesSerially) {
  EXPECT_EXIT(DirectBackendWithoutASchedulerScenario(), testing::ExitedWithCode(0), "");
}

void CheckExplicitBackendScheduler() {
  const RendererBitmap reference = SerialReference();
  tasks::TaskScheduler scheduler({.workerCount = 2});
  RendererTinySkia backend(RendererOptions{.scheduler = &scheduler});
  const Frame frame = Draw(backend);
  Require((frame.scheduledPasses > 0) == kThreadingEnabled,
          "the given scheduler ran the style pass");
  editor::tests::CompareBitmapToBitmap(frame.bitmap, reference, "direct_backend_matches",
                                       editor::tests::PixelmatchIdentityParams());
  Require(!testing::Test::HasFailure(), "the output matches serial rendering");
  Require(!DefaultSchedulerExists(1), "the default scheduler is not created");
}

TEST_F(RendererOptionsTest, DirectBackendUsesTheSchedulerItIsGiven) {
  EXPECT_EXIT(
      {
        CheckExplicitBackendScheduler();
        std::exit(0);
      },
      testing::ExitedWithCode(0), "");
}

TEST_F(RendererOptionsTest, SerialWithASchedulerFailsAnAssertion) {
  EXPECT_DEATH(
      {
        tasks::TaskScheduler scheduler({.workerCount = 1});
        Renderer renderer(
            RendererOptions{.scheduler = &scheduler, .threading = RendererThreading::Serial});
      },
      "RendererThreading::Serial takes no scheduler");
}

TEST(RendererOptionsBuildTest, BuildMatchesTheExpectedThreadingSetting) {
  // The test target and its compiled-out variant state the build they expect, so a transition
  // that left threading on fails here.
  const char* expected = std::getenv("DONNER_EXPECT_THREADING_ENABLED");
  if (expected == nullptr) {
    GTEST_SKIP() << "This run does not state the expected build";
  }
  EXPECT_EQ(kThreadingEnabled, std::string(expected) == "1");
}

}  // namespace
}  // namespace donner::svg
