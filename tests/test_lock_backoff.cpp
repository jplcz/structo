// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// `Traits::backoff_limit`: every spin lock takes the limit of its back-off from there, if it is there.

#include "scoped_threads.hpp"

#include <structo/sync/backoff.hpp>
#include <structo/sync/kernel_spin_lock.hpp>
#include <structo/sync/queue_rw_spin_lock.hpp>
#include <structo/sync/queue_spin_lock.hpp>
#include <structo/sync/rw_spin_lock.hpp>
#include <structo/sync/ticket_spin_lock.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>

using namespace structo::sync;

namespace {

/** A number that counts how often it is asked for. Real traits have a `static constexpr std::uint32_t`. */
struct counted_limit {
  static inline std::atomic<unsigned> uses{0};
  explicit operator std::uint32_t() const noexcept {
    ++uses;
    return 8;
  }
};
struct plain_traits {
  using owner_type = std::uintptr_t;
  static owner_type current_owner() noexcept { return std::hash<std::thread::id>()(std::this_thread::get_id()) | 1U; }
};
struct limited_traits : plain_traits {
  static constexpr std::uint32_t backoff_limit = 8;
};
struct counted_traits : plain_traits {
  static constexpr counted_limit backoff_limit{};
};

template <typename Traits> std::uint32_t longest() {
  backoff bo = structo::sync::detail::backoff_for<Traits>::make();
  EXPECT_EQ(bo.pending_spins(), 1u);
  for (int i = 0; i < 20; ++i)
    bo.spin();
  EXPECT_TRUE(bo.is_saturated());
  return bo.pending_spins();
}

TEST(LockBackoff, IsLimitedByTheTraits) {
  EXPECT_EQ(longest<limited_traits>(), 8u);
  EXPECT_EQ(longest<plain_traits>(), 1024u);
}

/** How many of its loops ask for the limit. */
template <typename F> unsigned uses_in(F f) {
  counted_limit::uses = 0;
  f();
  return counted_limit::uses;
}

TEST(LockBackoff, EveryLockUsesIt) {
  EXPECT_EQ(uses_in([] {
              const kernel_spin_lock<counted_traits> l;
              l.lock();
              l.unlock();
            }),
            1u);
  EXPECT_EQ(uses_in([] {
              const ticket_spin_lock<counted_traits> l;
              l.lock();
              l.unlock();
            }),
            1u);
  const rw_spin_lock<counted_traits> rw;
  EXPECT_EQ(uses_in([&rw] {
              rw.read_lock();
              rw.read_unlock();
            }),
            1u);
  EXPECT_EQ(uses_in([&rw] {
              rw.write_lock();
              rw.write_unlock();
            }),
            1u);
  const queue_rw_spin_lock<counted_traits> queue_rw;
  EXPECT_EQ(uses_in([&queue_rw] {
              queue_rw.read_lock();
              queue_rw.read_unlock();
            }),
            1u);
  EXPECT_EQ(uses_in([&queue_rw] {
              queue_rw_spin_lock<counted_traits>::node n;
              queue_rw.write_lock(n);
              queue_rw.write_unlock(n);
            }),
            1u);
}

// This one has a loop only if somebody else has the lock.
TEST(LockBackoff, TheQueueUsesItToo) {
  const queue_spin_lock<counted_traits> l;
  counted_limit::uses = 0;
  queue_spin_lock<counted_traits>::node mine;
  l.lock(mine);
  EXPECT_EQ(counted_limit::uses, 0u);
  with_threads([&l, &mine](scoped_threads &threads) {
    threads.spawn([&l]() noexcept {
      queue_spin_lock<counted_traits>::node n;
      l.lock(n);
      l.unlock(n);
    });
    while (counted_limit::uses == 0)
      std::this_thread::yield();
    l.unlock(mine);
  });
  EXPECT_EQ(counted_limit::uses, 1u);
}

} // namespace
