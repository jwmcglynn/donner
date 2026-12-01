#include "donner/svg/renderer/geode/GeodeHostTextureRetirement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <memory>
#include <thread>

namespace donner::geode {
namespace {

using testing::Eq;
using testing::IsFalse;
using testing::IsTrue;

/// A retirement with one lent loan whose lease counts its callbacks in \p calls.
struct Fixture {
  explicit Fixture(int& calls)
      : retirement(std::make_shared<GeodeHostTextureRetirement>(1)),
        lease(std::make_shared<HostTextureLease>([&calls] { ++calls; })),
        loan(GeodeHostTextureRetirement::Lend(retirement, gpu::Texture(), lease)) {}

  std::shared_ptr<GeodeHostTextureRetirement> retirement;
  std::shared_ptr<HostTextureLease> lease;
  std::shared_ptr<HostTextureLoan> loan;
};

TEST(GeodeHostTextureRetirementTest, ReleasedLoanWaitsForItsSubmissions) {
  int calls = 0;
  Fixture fixture(calls);
  fixture.retirement->retireCompleted(/*lastSubmittedSerial=*/4, /*completedSerial=*/4);
  EXPECT_THAT(fixture.lease->retired(), IsFalse()) << "a loan a frame names never retires";

  fixture.retirement->release(std::move(fixture.loan));
  EXPECT_THAT(fixture.retirement->hasAwaitingSubmissions(), IsTrue());
  fixture.retirement->retireCompleted(/*lastSubmittedSerial=*/7, /*completedSerial=*/5);
  EXPECT_THAT(fixture.lease->retired(), IsFalse()) << "submission 7 may still sample it";
  fixture.retirement->retireCompleted(/*lastSubmittedSerial=*/9, /*completedSerial=*/7);
  EXPECT_THAT(fixture.lease->retired(), IsTrue());
  EXPECT_THAT(calls, Eq(0)) << "callbacks run only in notifyRetired";
  EXPECT_THAT(fixture.retirement->hasAwaitingSubmissions(), IsFalse())
      << "a lease waiting only for its callback needs no GPU progress";
  EXPECT_THAT(fixture.retirement->hasPending(), IsTrue());

  fixture.retirement->notifyRetired();
  fixture.retirement->notifyRetired();
  EXPECT_THAT(calls, Eq(1));
}

TEST(GeodeHostTextureRetirementTest, RetireAllRetiresLiveAndReleasedLoansOnce) {
  int liveCalls = 0;
  int releasedCalls = 0;
  Fixture live(liveCalls);
  Fixture released(releasedCalls);
  // Both loans of one retirement.
  std::shared_ptr<HostTextureLoan> second =
      GeodeHostTextureRetirement::Lend(live.retirement, gpu::Texture(), released.lease);
  live.retirement->release(std::move(second));

  live.retirement->retireAll();
  live.retirement->notifyRetired();
  EXPECT_THAT(live.lease->retired(), IsTrue());
  EXPECT_THAT(released.lease->retired(), IsTrue());
  EXPECT_THAT(liveCalls, Eq(1));
  EXPECT_THAT(releasedCalls, Eq(1));

  // A loan released after it retired, as when a frame outlives a lost device, stays retired once.
  live.retirement->release(std::move(live.loan));
  live.retirement->retireCompleted(10, 10);
  live.retirement->notifyRetired();
  EXPECT_THAT(liveCalls, Eq(1));
  EXPECT_THAT(live.retirement->countsForTesting().released, Eq(0u));
}

TEST(GeodeHostTextureRetirementTest, ReleaseFromAnotherThread) {
  int calls = 0;
  Fixture fixture(calls);
  std::thread([&] { fixture.retirement->release(std::move(fixture.loan)); }).join();
  EXPECT_THAT(fixture.retirement->hasPending(), IsTrue());
  fixture.retirement->retireCompleted(0, 0);
  fixture.retirement->notifyRetired();
  EXPECT_THAT(calls, Eq(1));
  EXPECT_THAT(fixture.retirement->hasPending(), IsFalse());
}

TEST(GeodeHostTextureRetirementTest, CallbackMayLendAndReleaseAnotherTexture) {
  // A callback that lends another texture, as a host binding its next frame does, while the
  // retirement is notifying.
  int calls = 0;
  int nextCalls = 0;
  auto retirement = std::make_shared<GeodeHostTextureRetirement>(1);
  std::shared_ptr<HostTextureLoan> next;
  auto lease = std::make_shared<HostTextureLease>([&] {
    ++calls;
    next = GeodeHostTextureRetirement::Lend(
        retirement, gpu::Texture(), std::make_shared<HostTextureLease>([&] { ++nextCalls; }));
  });
  retirement->release(GeodeHostTextureRetirement::Lend(retirement, gpu::Texture(), lease));
  retirement->retireCompleted(1, 1);
  retirement->notifyRetired();
  ASSERT_THAT(next, testing::NotNull());
  EXPECT_THAT(next->lease->retired(), IsFalse());
  retirement->release(std::move(next));
  retirement->retireCompleted(2, 2);
  retirement->notifyRetired();
  EXPECT_THAT(calls, Eq(1));
  EXPECT_THAT(nextCalls, Eq(1));
}

TEST(GeodeHostTextureRetirementTest, ReclaimReturnsNothingBeforeRetirement) {
  int calls = 0;
  Fixture fixture(calls);
  EXPECT_THAT(fixture.lease->reclaimTexture().isValid(), IsFalse());
}

}  // namespace
}  // namespace donner::geode
