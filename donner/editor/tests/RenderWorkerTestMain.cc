#include <gmock/gmock.h>

#include "donner/base/tasks/DefaultTaskScheduler.h"

int main(int argc, char** argv) {
  ::testing::InitGoogleMock(&argc, argv);
  const int result = RUN_ALL_TESTS();
  // Join renderer preparation workers before LLVM writes the process's coverage counters.
  donner::tasks::ShutdownDefaultTaskScheduler();
  return result;
}
