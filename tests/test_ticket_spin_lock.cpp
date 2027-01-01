// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>

#include "scoped_threads.hpp"
#include <reloco/lifetime.hpp>
#include <structo/sync/softlock_detector.hpp>
#include <structo/sync/ticket_spin_lock.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <thread>
#include <type_traits>
#include <vector>

using structo::sync::ticket_spin_lock;

namespace {

// Fake kernel backend: reports an adjustable "current thread" pointer-sized
// id so tests can simulate several distinct callers without real threads.
struct fake_owner_traits {
  using owner_type = std::uintptr_t;

  static inline std::atomic<owner_type> current{1};

  static owner_type current_owner() noexcept { return current; }
};

using test_lock = ticket_spin_lock<fake_owner_traits>;

// Fake kernel backend with a tiny softlock tick limit, to exercise the
// `softlock_detector` wired into `lock()`'s contended spin without
// having to actually spin millions of times.
struct fake_owner_traits_low_softlock_limit {
  using owner_type = std::uintptr_t;

  static constexpr structo::sync::softlock_detector::counter_type softlock_limit = 4;

  static inline std::atomic<owner_type> current{1};

  static owner_type current_owner() noexcept { return current; }
};

/** @brief Fixture for `ticket_spin_lock` tests; resets the fake "current owner" before each test. */
class TicketSpinLockTest : public ::testing::Test {
protected:
  void SetUp() override { fake_owner_traits::current = 1; }
};

} // namespace

TEST_F(TicketSpinLockTest, StartsUnlocked) {
  test_lock lock;
  EXPECT_FALSE(lock.is_locked());
  EXPECT_FALSE(lock.is_locked_by_current());
}

TEST_F(TicketSpinLockTest, LockAcquiresAndMarksCurrentAsOwner) {
  test_lock lock;
  lock.lock();
  EXPECT_TRUE(lock.is_locked());
  EXPECT_TRUE(lock.is_locked_by_current());
  lock.unlock();
}

TEST_F(TicketSpinLockTest, UnlockReleasesLock) {
  test_lock lock;
  lock.lock();
  lock.unlock();
  EXPECT_FALSE(lock.is_locked());
  EXPECT_FALSE(lock.is_locked_by_current());
}

TEST_F(TicketSpinLockTest, TryLockSucceedsWhenUnlocked) {
  test_lock lock;
  EXPECT_TRUE(lock.try_lock());
  EXPECT_TRUE(lock.is_locked_by_current());
  lock.unlock();
}

TEST_F(TicketSpinLockTest, TryLockFailsWhenHeldByAnotherOwner) {
  test_lock lock;
  fake_owner_traits::current = 1;
  lock.lock();

  fake_owner_traits::current = 2;
  EXPECT_FALSE(lock.try_lock());

  fake_owner_traits::current = 1;
  lock.unlock();
}

TEST_F(TicketSpinLockTest, IsLockedByCurrentReflectsWhichOwnerLocked) {
  test_lock lock;
  fake_owner_traits::current = 1;
  lock.lock();

  fake_owner_traits::current = 2;
  EXPECT_TRUE(lock.is_locked());
  EXPECT_FALSE(lock.is_locked_by_current());

  fake_owner_traits::current = 1;
  EXPECT_TRUE(lock.is_locked_by_current());
  lock.unlock();
}

TEST_F(TicketSpinLockTest, UnlockByNonOwnerTraps) {
  test_lock lock;
  fake_owner_traits::current = 1;
  lock.lock();

  fake_owner_traits::current = 2;
  // gtest's death-test macro expands to libc fprintf calls outside our control.
  EXPECT_DEATH({ lock.unlock(); }, "");

  // Restore the real owner so the fixture's lock can be safely destroyed.
  fake_owner_traits::current = 1;
  lock.unlock();
}

TEST_F(TicketSpinLockTest, RecursiveLockByCurrentOwnerTraps) {
  test_lock lock;
  lock.lock();
  // gtest's death-test macro expands to libc fprintf calls outside our control.
  EXPECT_DEATH({ lock.lock(); }, "");
  lock.unlock();
}

TEST_F(TicketSpinLockTest, DoubleUnlockTraps) {
  test_lock lock;
  lock.lock();
  lock.unlock();
  // gtest's death-test macro expands to libc fprintf calls outside our control.
  EXPECT_DEATH({ lock.unlock(); }, "");
}

TEST_F(TicketSpinLockTest, DestroyingHeldLockTraps) {
  // gtest's death-test macro expands to libc fprintf calls outside our control.
  EXPECT_DEATH(
      {
        test_lock lock;
        lock.lock();
      },
      "");
}

TEST_F(TicketSpinLockTest, DestroyingUnlockedLockIsFine) {
  {
    test_lock lock;
  }
  SUCCEED();
}

TEST_F(TicketSpinLockTest, TicketsAreServedInArrivalOrder) {
  test_lock lock;

  // Single-threaded sanity check that acquiring/releasing for distinct
  // owners in sequence always lets the next caller through immediately
  // once the previous one has unlocked -- real cross-thread ordering is
  // covered by MutualExclusionHoldsAcrossConcurrentThreads below.
  fake_owner_traits::current = 1;
  lock.lock();
  lock.unlock();

  fake_owner_traits::current = 2;
  lock.lock();
  EXPECT_TRUE(lock.is_locked_by_current());
  lock.unlock();

  fake_owner_traits::current = 3;
  lock.lock();
  EXPECT_TRUE(lock.is_locked_by_current());
  lock.unlock();
}

TEST(TicketSpinLockConcurrencyTest, MutualExclusionHoldsAcrossConcurrentThreads) {
  // Thread-local pointer identity: a stable, unique owner id per thread
  // with zero shared mutable state to race on (unlike a shared `current`
  // static), so this traits type is safe to use concurrently.
  struct thread_owner_traits {
    using owner_type = std::uintptr_t;

    static owner_type current_owner() noexcept {
      thread_local int marker = 0;
      return reinterpret_cast<std::uintptr_t>(&marker);
    }
  };

  ticket_spin_lock<thread_owner_traits> lock;
  std::atomic<int> shared_counter{0};
  constexpr int num_threads = 4;
  constexpr int increments_per_thread = 2000;

  with_threads([&lock, &shared_counter](scoped_threads &threads) {
    for (int i = 0; i < num_threads; ++i) {
      threads.spawn([&lock, &shared_counter]() noexcept {
        for (int j = 0; j < increments_per_thread; ++j) {
          lock.lock();
          // Two steps, not an atomic increment: only the mutual exclusion under test keeps every count.
          shared_counter.store(shared_counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
          lock.unlock();
        }
      });
    }
  });

  EXPECT_EQ(shared_counter.load(), num_threads * increments_per_thread);
}

// The tickets wrap around in the middle of this, and `try_lock` has to see what the last holder wrote: the counter is
// a plain one, so ThreadSanitizer finds it if not.
TEST(TicketSpinLockThreadingTest, TicketsWrapAroundAndTryLockSeesTheLastHoldersWrites) {
  struct thread_owner_traits {
    using owner_type = std::uintptr_t;
    static owner_type current_owner() noexcept { return std::hash<std::thread::id>()(std::this_thread::get_id()) | 1U; }
  };
  using lock_type = ticket_spin_lock<thread_owner_traits>;
  static_assert(std::is_same_v<lock_type::ticket_type, std::uintptr_t>, "as lock-free as the owner");

  const lock_type lock(std::numeric_limits<lock_type::ticket_type>::max() - 1000);
  int counter = 0;
  with_threads([&lock, &counter](scoped_threads &threads) {
    for (int i = 0; i < 4; ++i) {
      threads.spawn([&lock, &counter, i]() noexcept {
        for (int j = 0; j < 1000; ++j) {
          if (i % 2 == 0)
            lock.lock();
          else
            while (!lock.try_lock())
              std::this_thread::yield();
          RELOCO_UNSAFE("the lock under test protects it") { ++counter; }
          lock.unlock();
        }
      });
    }
  });
  EXPECT_EQ(counter, 4000);
  EXPECT_FALSE(lock.is_locked());
}

TEST(TicketSpinLockSoftlockTest, ContendedLockTrapsAfterSoftlockLimit) {
  using lowlimit_lock = ticket_spin_lock<fake_owner_traits_low_softlock_limit>;

  lowlimit_lock lock;
  fake_owner_traits_low_softlock_limit::current = 1;
  lock.lock();

  // Owner 1 never releases, so owner 2's `lock()` spins forever against
  // the softlock_detector wired into the contended loop -- it should
  // trap well before actually spinning forever.
  fake_owner_traits_low_softlock_limit::current = 2;
  // gtest's death-test macro expands to libc fprintf calls outside our control.
  EXPECT_DEATH({ lock.lock(); }, "");

  // Restore the real owner so the lock can be safely destroyed.
  fake_owner_traits_low_softlock_limit::current = 1;
  lock.unlock();
}
