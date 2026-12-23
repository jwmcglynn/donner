#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <latch>
#include <thread>

#include "donner/svg/DocumentState.h"

namespace donner::svg {
namespace {

constexpr int kIterations = 200000;

/// Whether each side is inside the lock. A side writes its own flag only while it holds the lock,
/// so the other side never sees it set.
struct Occupancy {
  alignas(128) std::atomic<bool> reader = false;
  alignas(128) std::atomic<bool> writer = false;
};

/// Enter with \p own set and return true if \p other was inside at the same time.
bool Overlaps(std::atomic<bool>& own, const std::atomic<bool>& other) {
  own.store(true, std::memory_order_relaxed);
  bool overlapped = false;
  for (int i = 0; i < 40; ++i) {
    overlapped |= other.load(std::memory_order_relaxed);
  }
  own.store(false, std::memory_order_relaxed);
  return overlapped;
}

/// Run \p read and \p write \ref kIterations times each on two threads that start together.
template <typename Read, typename Write>
void OnTwoThreads(const Read& read, const Write& write) {
  std::latch start(2);
  std::thread reader([&] {
    start.arrive_and_wait();
    for (int i = 0; i < kIterations; ++i) {
      read();
    }
  });
  start.arrive_and_wait();
  for (int i = 0; i < kIterations; ++i) {
    write();
  }
  reader.join();
}

/// @test A reader and a writer that wait for each other are never inside together.
TEST(DocumentAccessLockTests, WaitingReaderAndWriterExcludeEachOther) {
  DocumentAccessLock lock;
  Occupancy occupancy;
  int readerOverlaps = 0;
  int writerOverlaps = 0;

  OnTwoThreads(
      [&] {
        lock.lockRead();
        readerOverlaps += Overlaps(occupancy.reader, occupancy.writer) ? 1 : 0;
        lock.unlockRead();
      },
      [&] {
        lock.lockWrite();
        writerOverlaps += Overlaps(occupancy.writer, occupancy.reader) ? 1 : 0;
        lock.unlockWrite();
      });

  EXPECT_THAT(readerOverlaps, testing::Eq(0));
  EXPECT_THAT(writerOverlaps, testing::Eq(0));
}

/// @test A reader and a writer that only try the lock are never inside together, and each gets in
/// when the other is out.
TEST(DocumentAccessLockTests, TryingReaderAndWriterExcludeEachOther) {
  DocumentAccessLock lock;
  Occupancy occupancy;
  int readerOverlaps = 0;
  int writerOverlaps = 0;
  const auto tryRead = [&] {
    if (!lock.tryLockRead()) {
      return false;
    }
    readerOverlaps += Overlaps(occupancy.reader, occupancy.writer) ? 1 : 0;
    lock.unlockRead();
    return true;
  };
  const auto tryWrite = [&] {
    if (!lock.tryLockWrite()) {
      return false;
    }
    writerOverlaps += Overlaps(occupancy.writer, occupancy.reader) ? 1 : 0;
    lock.unlockWrite();
    return true;
  };

  EXPECT_TRUE(tryRead());
  EXPECT_TRUE(tryWrite());
  OnTwoThreads(tryRead, tryWrite);
  EXPECT_TRUE(tryRead());
  EXPECT_TRUE(tryWrite());

  EXPECT_THAT(readerOverlaps, testing::Eq(0));
  EXPECT_THAT(writerOverlaps, testing::Eq(0));
}

/// @test A reader that arrives while another reader upgrades to the write lock is never inside
/// together with it.
TEST(DocumentAccessLockTests, UpgradeWhileReaderEnters) {
  DocumentAccessLock lock;
  Occupancy occupancy;
  int readerOverlaps = 0;
  int writerOverlaps = 0;
  const auto read = [&] {
    lock.lockRead();
    readerOverlaps += Overlaps(occupancy.reader, occupancy.writer) ? 1 : 0;
    lock.unlockRead();
  };
  const auto tryUpgrade = [&]() DONNER_NO_THREAD_SAFETY_ANALYSIS {
    lock.lockRead();
    if (!lock.tryUpgradeReadToWrite()) {
      lock.unlockRead();
      return false;
    }
    writerOverlaps += Overlaps(occupancy.writer, occupancy.reader) ? 1 : 0;
    lock.unlockWrite();
    return true;
  };

  EXPECT_TRUE(tryUpgrade());
  OnTwoThreads(read, tryUpgrade);
  EXPECT_TRUE(tryUpgrade());

  EXPECT_THAT(readerOverlaps, testing::Eq(0));
  EXPECT_THAT(writerOverlaps, testing::Eq(0));
}

/// @test A writer can turn its lock into a read lock while a reader is trying to enter.
TEST(DocumentAccessLockTests, DowngradeWhileReaderEnters) {
  DocumentAccessLock lock;
  Occupancy occupancy;
  int readerOverlaps = 0;
  int writerOverlaps = 0;

  OnTwoThreads(
      [&] {
        lock.lockRead();
        readerOverlaps += Overlaps(occupancy.reader, occupancy.writer) ? 1 : 0;
        lock.unlockRead();
      },
      [&] {
        lock.lockWrite();
        writerOverlaps += Overlaps(occupancy.writer, occupancy.reader) ? 1 : 0;
        lock.downgradeWriteToRead();
        lock.unlockRead();
      });

  EXPECT_THAT(readerOverlaps, testing::Eq(0));
  EXPECT_THAT(writerOverlaps, testing::Eq(0));
}

}  // namespace
}  // namespace donner::svg
