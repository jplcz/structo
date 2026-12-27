// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>
#include <structo/sync/guarded_rw_spin_mutex.hpp>
#include <structo/sync/guarded_spin_mutex.hpp>
#include <structo/sync/irq_guard.hpp>
#include <structo/sync/irq_rw_spin_lock.hpp>
#include <structo/sync/irq_spin_lock.hpp>
#include <structo/sync/kernel_spin_lock.hpp>
#include <structo/sync/lock_guards.hpp>
#include <structo/sync/queue_rw_spin_lock.hpp>
#include <structo/sync/queue_spin_lock.hpp>
#include <structo/sync/rw_spin_lock.hpp>
#include <structo/sync/ticket_spin_lock.hpp>

#include <atomic>
#include <cstdint>

using namespace structo::sync;

namespace {

struct owner_traits {
  using owner_type = std::uintptr_t;
  static owner_type current_owner() noexcept { return 1; }
};

struct irq_traits {
  using flags_type = int;
  static inline std::atomic<int> depth{0};
  static flags_type hw_save_irqs() noexcept { return depth++; }
  static void hw_restore_irqs(flags_type f) noexcept { depth = f; }
};

// Callees demanding proof.
void needs_held(lock_held_token) noexcept {}
void needs_cs(critical_section_token) noexcept {}

using kernel_lock = kernel_spin_lock<owner_traits>;
using ticket_lock = ticket_spin_lock<owner_traits>;
using queue_lock = queue_spin_lock<owner_traits>;
using rw_lock = rw_spin_lock<owner_traits>;
using queue_rw_lock = queue_rw_spin_lock<owner_traits>;

} // namespace

TEST(LockGuards, ExclusiveScopedLockAndTokenForNodeFreeLocks) {
  kernel_lock k;
  ticket_lock t;
  {
    auto g = k.scoped_lock();
    EXPECT_TRUE(k.is_locked());
    needs_held(g.token());
  }
  EXPECT_FALSE(k.is_locked());
  {
    auto g = t.scoped_lock();
    EXPECT_TRUE(t.is_locked());
    needs_held(g.token());
  }
  EXPECT_FALSE(t.is_locked());
}

TEST(LockGuards, QueueLockGuardTakesCallerNode) {
  queue_lock q;
  queue_lock::node n;
  {
    auto g = q.scoped_lock(n);
    EXPECT_TRUE(q.is_locked());
    needs_held(g.token());
  }
  EXPECT_FALSE(q.is_locked());
}

TEST(LockGuards, WithLockForwardsResultAndAcceptsTokenOrNoArgs) {
  kernel_lock k;
  queue_lock q;
  EXPECT_EQ(k.with_lock([](lock_held_token h) {
    needs_held(h);
    return 1;
  }),
            1);
  EXPECT_EQ(k.with_lock([] { return 2; }), 2);
  EXPECT_EQ(q.with_lock([](lock_held_token h) {
    needs_held(h);
    return 3;
  }),
            3);
  EXPECT_FALSE(k.is_locked());
  EXPECT_FALSE(q.is_locked());
}

TEST(LockGuards, ReaderWriterGuards) {
  rw_lock rw;
  queue_rw_lock qrw;
  queue_rw_lock::node n;
  {
    auto r = rw.scoped_read_lock();
    EXPECT_TRUE(rw.is_read_locked());
    needs_held(r.token());
  }
  {
    auto w = rw.scoped_write_lock();
    EXPECT_TRUE(rw.is_write_locked());
    needs_held(w.token());
  }
  {
    auto w = qrw.scoped_write_lock(n);
    EXPECT_TRUE(qrw.is_write_locked());
  }
  EXPECT_EQ(rw.with_read_lock([](lock_held_token) { return 4; }), 4);
  EXPECT_EQ(rw.with_write_lock([] { return 5; }), 5);
  EXPECT_EQ(qrw.with_read_lock([] { return 6; }), 6);
  EXPECT_EQ(qrw.with_write_lock([](lock_held_token) { return 7; }), 7);
  EXPECT_FALSE(rw.is_locked());
  EXPECT_FALSE(qrw.is_locked());
}

TEST(LockGuards, IrqWrappersAndGuardedMutexesHaveTheSameCallWrappers) {
  irq_spin_lock<kernel_lock, irq_guard<irq_traits>> il;
  irq_spin_lock<queue_lock, irq_guard<irq_traits>> iq;
  irq_rw_spin_lock<rw_lock, irq_guard<irq_traits>> irw;
  EXPECT_EQ(il.with_lock([](critical_section_token cs) {
    needs_cs(cs);
    return 1;
  }),
            1);
  EXPECT_EQ(iq.with_lock([] { return 2; }), 2);
  EXPECT_EQ(irw.with_read_lock([](critical_section_token cs) {
    needs_cs(cs);
    return 3;
  }),
            3);
  EXPECT_EQ(irw.with_write_lock([] { return 4; }), 4);

  guarded_spin_mutex<int, kernel_lock> gm(10);
  guarded_spin_mutex<int, queue_lock, irq_guard<irq_traits>> gq(20);
  EXPECT_EQ(gm.with_lock([](int &v, lock_held_token h) {
    needs_held(h);
    return v + 1;
  }),
            11);
  EXPECT_EQ(gq.with_lock([](int &v, critical_section_token cs) {
    needs_cs(cs);
    return v + 1;
  }),
            21);

  guarded_rw_spin_mutex<int, rw_lock> grw(30);
  EXPECT_EQ(grw.with_read_lock([](const int &v, lock_held_token) { return v; }), 30);
  EXPECT_EQ(grw.with_write_lock([](int &v) { return ++v; }), 31);

  EXPECT_EQ(irq_traits::depth, 0);
}
