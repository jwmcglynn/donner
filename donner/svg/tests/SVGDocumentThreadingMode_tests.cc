#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/base/ThreadingConfig.h"
#include "donner/svg/SVGDocument.h"

namespace donner::svg {
namespace {

using ::testing::Eq;
using ::testing::Gt;
using ::testing::IsEmpty;
using ::testing::Not;

TEST(SVGDocumentThreadingModeTests, SingleThreadedAccessWorksInBothBuildModes) {
  SVGDocument document;
  EXPECT_THAT(document.threadingMode(), Eq(ThreadingMode::SingleThreaded));
  document.setCanvasSize(64, 32);
  EXPECT_THAT(document.canvasSize(), Eq(Vector2i(64, 32)));
  EXPECT_THAT(document.handle()->mutationSequence(), Gt(0u));
  const DocumentMutationLogSnapshot log = document.handle()->mutationRecordsSince(0);
  EXPECT_THAT(log.records, Not(IsEmpty()));
}

#if DONNER_THREADING_ENABLED
TEST(SVGDocumentThreadingModeTests, ConcurrentDomAllowedWhenThreadingEnabled) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  EXPECT_THAT(document.threadingMode(), Eq(ThreadingMode::ConcurrentDom));
  document.setCanvasSize(80, 40);
  EXPECT_THAT(document.canvasSize(), Eq(Vector2i(80, 40)));
}
#else
TEST(SVGDocumentThreadingModeTests, ConcurrentDomRejectedWhenThreadingDisabled) {
  SVGDocument document;
  EXPECT_DEATH(document.setThreadingMode(ThreadingMode::ConcurrentDom),
               "ThreadingMode::ConcurrentDom requires threading enabled");
}
#endif

}  // namespace
}  // namespace donner::svg
