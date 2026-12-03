/// @file
/// The `--threads` option of donner-cli: parsing, its bound, and the default task scheduler it
/// configures. The default scheduler is global to the process and configurable only before first
/// use, so each case that renders runs in a child process of its own and reports through the exit
/// status. The test also runs with threading compiled out
/// (`ci_no_threads_donner_svg_tool_threads_tests`), where every count renders serially.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include "donner/base/ThreadingConfig.h"
#include "donner/base/tasks/DefaultTaskScheduler.h"
#include "donner/svg/tool/DonnerSvgTool.h"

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

/// The worker count a scheduler configured with \p requested workers starts.
constexpr std::size_t Started(std::size_t requested) {
  return kThreadingEnabled ? requested : 0;
}

int RunTool(const std::vector<std::string>& args, std::ostringstream* out,
            std::ostringstream* err) {
  std::vector<std::string> storage{"donner-cli"};
  storage.insert(storage.end(), args.begin(), args.end());
  std::vector<char*> argv;
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  return RunDonnerSvgTool(static_cast<int>(argv.size()), argv.data(), *out, *err);
}

/// Whether the default scheduler exists: configuration is refused once it does.
bool DefaultSchedulerExists() {
  return !tasks::ConfigureDefaultTaskScheduler({.workerCount = 1});
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(stream), {});
}

class DonnerSvgToolThreadsTest : public testing::Test {
protected:
  void SetUp() override {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    dir_ = std::filesystem::path(testing::TempDir()) /
           ("donner_svg_tool_threads_" +
            std::string(testing::UnitTest::GetInstance()->current_test_info()->name()));
    // Not cleared here: each child process runs SetUp again, and the outputs of earlier children
    // must survive it. TearDown, which only the parent reaches, removes the directory.
    std::filesystem::create_directories(dir_);
    // Wide enough for the scheduled style pass, with class rules that give rects different fills.
    std::string source =
        "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='34'><style>"
        ".a{fill:#c03}.b{fill:#3c0;opacity:0.5}rect.c{fill:#03c}</style>";
    static constexpr const char* kClasses[] = {"a", "b", "c"};
    for (int i = 0; i < 1088; ++i) {
      source += "<rect class='" + std::string(kClasses[i % 3]) + "' x='" + std::to_string(i % 64) +
                "' y='" + std::to_string(i / 64 * 2) + "' width='1' height='2'/>";
    }
    std::ofstream(input()) << source << "</svg>";
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  [[nodiscard]] std::string input() const { return (dir_ / "input.svg").string(); }
  [[nodiscard]] std::string output(const std::string& name) const { return (dir_ / name).string(); }

  /// Renders the input to \p png with \p threadArgs and requires success.
  void Render(const std::vector<std::string>& threadArgs, const std::string& png) {
    std::vector<std::string> args{input(), "--output", png, "--quiet"};
    args.insert(args.end(), threadArgs.begin(), threadArgs.end());
    std::ostringstream out;
    std::ostringstream err;
    Require(RunTool(args, &out, &err) == 0, "the tool rendered");
  }

  std::filesystem::path dir_;
};

TEST_F(DonnerSvgToolThreadsTest, RejectsCountsOutsideTheBound) {
  for (const std::string value :
       {"65", "-1", "1000", "99999999999999999999", "abc", "1.5", "+2", "2x", " 2", ""}) {
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(RunTool({input(), "--threads", value}, &out, &err), 1) << "value: " << value;
    EXPECT_THAT(err.str(),
                testing::HasSubstr("Invalid --threads value (must be an integer from 0 to 64)"))
        << "value: " << value;
  }
  std::ostringstream out;
  std::ostringstream err;
  EXPECT_EQ(RunTool({input(), "--threads"}, &out, &err), 1);
  EXPECT_THAT(err.str(), testing::HasSubstr("Missing value for --threads"));
  // A rejected count configures nothing.
  EXPECT_FALSE(DefaultSchedulerExists());
}

TEST_F(DonnerSvgToolThreadsTest, HelpListsTheOption) {
  std::ostringstream out;
  std::ostringstream err;
  EXPECT_EQ(RunTool({"--help"}, &out, &err), 0);
  EXPECT_THAT(out.str(), testing::HasSubstr("--threads <n>"));
}

TEST_F(DonnerSvgToolThreadsTest, ZeroRendersSerially) {
  EXPECT_EXIT(
      {
        Render({"--threads", "0"}, output("serial.png"));
        // The render used the default scheduler, which --threads 0 left without workers, so no
        // task ran off the calling thread.
        Require(DefaultSchedulerExists(), "the render used the default scheduler");
        Require(tasks::DefaultTaskScheduler().workerCount() == 0, "no worker started");
        tasks::ShutdownDefaultTaskScheduler();
        std::exit(0);
      },
      testing::ExitedWithCode(0), "");
}

TEST_F(DonnerSvgToolThreadsTest, CountConfiguresTheDefaultScheduler) {
  for (const std::size_t count : {1, 2, 64}) {
    EXPECT_EXIT(
        {
          Render({"--threads", std::to_string(count)}, output("threads.png"));
          Require(DefaultSchedulerExists(), "the render used the default scheduler");
          Require(tasks::DefaultTaskScheduler().workerCount() == Started(count),
                  "the requested workers started");
          tasks::ShutdownDefaultTaskScheduler();
          std::exit(0);
        },
        testing::ExitedWithCode(0), "")
        << "count: " << count;
  }
}

TEST_F(DonnerSvgToolThreadsTest, WithoutTheOptionTheLibraryDefaultApplies) {
  EXPECT_EXIT(
      {
        Render({}, output("default.png"));
        Require(DefaultSchedulerExists(), "the render used the default scheduler");
        Require(tasks::DefaultTaskScheduler().workerCount() == Started(tasks::DefaultWorkerCount()),
                "the default worker count");
        tasks::ShutdownDefaultTaskScheduler();
        std::exit(0);
      },
      testing::ExitedWithCode(0), "");
}

TEST_F(DonnerSvgToolThreadsTest, OutputIsTheSameForEveryCount) {
  const std::vector<std::vector<std::string>> modes = {
      {"--threads", "0"}, {"--threads", "1"}, {"--threads", "4"}, {}};
  for (std::size_t i = 0; i < modes.size(); ++i) {
    EXPECT_EXIT(
        {
          Render(modes[i], output("mode" + std::to_string(i) + ".png"));
          tasks::ShutdownDefaultTaskScheduler();
          std::exit(0);
        },
        testing::ExitedWithCode(0), "");
  }
  const std::string serial = ReadFile(output("mode0.png"));
  ASSERT_THAT(serial, testing::Not(testing::IsEmpty()));
  // Asserts byte-identical PNG output across thread counts (strictly stronger than pixel parity).
  for (std::size_t i = 1; i < modes.size(); ++i) {
    EXPECT_EQ(ReadFile(output("mode" + std::to_string(i) + ".png")), serial) << "mode " << i;
  }
}

}  // namespace
}  // namespace donner::svg
