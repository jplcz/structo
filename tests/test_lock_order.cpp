// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "scoped_threads.hpp"

#include <gtest/gtest.h>
#include <microfmt/microfmt.hpp>
#include <structo/sync/guarded_spin_mutex.hpp>
#include <structo/sync/irq_spin_lock.hpp>
#include <structo/sync/kernel_spin_lock.hpp>
#include <structo/sync/lock_order.hpp>
#include <structo/sync/queue_rw_spin_lock.hpp>
#include <structo/sync/queue_spin_lock.hpp>
#include <structo/sync/rw_spin_lock.hpp>
#include <structo/sync/ticket_spin_lock.hpp>

#include <reloco/array.hpp>
#include <reloco/guarded_mutex.hpp>
#include <reloco/spin_lock.hpp>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

using namespace structo::sync;

namespace {

/// A machine with one CPU; each test has its own, as the checker belongs to the program.
template <int Test> struct env {
  using flags_type = bool;
  static inline std::atomic<bool> enabled{true};
  static inline std::atomic<bool> handler{false};
  static inline const reloco::guarded_mutex<std::vector<std::string>, reloco::spin_lock> reports;

  static flags_type hw_save_irqs() noexcept { return enabled.exchange(false); }
  static void hw_restore_irqs(flags_type f) noexcept { enabled = f; }
  static bool irqs_enabled() noexcept { return enabled; }
  static bool in_interrupt() noexcept { return handler; }
  static const held_locks<4> &held() noexcept {
    static const held_locks<4> h;
    return h;
  }
  static void report(const lock_order_report &r) noexcept {
    EXPECT_FALSE(irqs_enabled());
    const auto text = microfmt::format<256>("{}", r);
    std::string line;
    for (const char c : text.view())
      line.push_back(c);
    reports.lock()->push_back(line.substr(17));
  }
  static std::vector<std::string> take() {
    auto g = reports.lock();
    std::vector<std::string> v;
    v.swap(*g);
    return v;
  }
  /// Runs `f` as the handler of an interrupt.
  template <typename F> static void interrupt(F f) {
    handler = true;
    const bool before = enabled.exchange(false);
    f();
    enabled = before;
    handler = false;
  }
};
using lines = std::vector<std::string>;

struct owner {
  using owner_type = std::uintptr_t;
  static owner_type current_owner() noexcept { return 1; }
};

template <int Test> inline const lock_order<env<Test>, 32> order{};

template <int Test> struct classes {
  static inline const lock_class a{"a"};
  static inline const lock_class b{"b"};
  static inline const lock_class c{"c"};
  static inline const lock_class d{"d"};
  static inline const lock_class queues{"queues", same_class::by_address};
  static inline const lock_class any{"any", same_class::any_order};
};
template <int Test, const lock_class &C> using traits = ordered_traits<owner, order<Test>, C>;

} // namespace

TEST(LockOrder, FindsAnInversion) {
  using e = env<1>;
  using k = classes<1>;
  const kernel_spin_lock<traits<1, k::a>> a;
  const ticket_spin_lock<traits<1, k::b>> b;
  const kernel_spin_lock<traits<1, k::c>> c, other;
  for (int i = 0; i < 2; ++i) {
    a.with_lock([&] { b.with_lock([] {}); });
    b.with_lock([&] { c.with_lock([] {}); });
    a.with_lock([&] { other.with_lock([] {}); });
  }
  EXPECT_EQ(e::take(), lines{});
  EXPECT_TRUE(order<1>.has_seen(k::a, k::b));
  EXPECT_FALSE(order<1>.has_seen(k::b, k::a));
  for (int i = 0; i < 2; ++i)
    b.with_lock([&] { a.with_lock([] {}); });
  EXPECT_EQ(e::take(), lines{"\"a\" acquired with \"b\" held, elsewhere the other way round: a -> b"});
  // Through b, and with another lock of c's class. (The shortest way there is a -> c.)
  other.with_lock([&] { b.with_lock([] {}); });
  EXPECT_EQ(e::take(), lines{"\"b\" acquired with \"c\" held, elsewhere the other way round: b -> c"});
  EXPECT_TRUE(e::enabled);
}

TEST(LockOrder, FindsLongCircles) {
  using e = env<2>;
  using k = classes<2>;
  const kernel_spin_lock<traits<2, k::a>> a;
  const kernel_spin_lock<traits<2, k::b>> b;
  const kernel_spin_lock<traits<2, k::c>> c;
  const kernel_spin_lock<traits<2, k::d>> d;
  a.with_lock([&] { b.with_lock([] {}); });
  c.with_lock([&] { d.with_lock([] {}); });
  b.with_lock([&] { c.with_lock([] {}); });
  EXPECT_EQ(e::take(), lines{});
  d.with_lock([&] { a.with_lock([] {}); });
  EXPECT_EQ(e::take(), lines{"\"a\" acquired with \"d\" held, elsewhere the other way round: a -> b -> c -> d"});
  // What is wrong is not part of the order: this one is right.
  b.with_lock([&] { d.with_lock([] {}); });
  EXPECT_EQ(e::take(), lines{});
}

TEST(LockOrder, FollowsAllLocksOfTheFamily) {
  using e = env<3>;
  using k = classes<3>;
  const rw_spin_lock<traits<3, k::a>> rw;
  const queue_rw_spin_lock<traits<3, k::b>> qrw;
  const queue_spin_lock<traits<3, k::c>> q;
  const guarded_spin_mutex<int, ticket_spin_lock<traits<3, k::d>>> m{1};
  using irq_lock = irq_spin_lock<kernel_spin_lock<traits<3, k::any>>, irq_guard<e>>;
  const irq_lock i;
  const auto &held = e::held();
  rw.with_read_lock([&] {
    qrw.with_write_lock([&] {
      EXPECT_EQ(held.size(), 2u); // not the queue inside as well
      q.with_lock([&] {
        const auto g = m.lock();
        EXPECT_EQ(held.size(), 4u);
      });
    });
    qrw.with_read_lock([&] { EXPECT_EQ(held.size(), 2u); });
  });
  EXPECT_EQ(held.size(), 0u);
  {
    const auto g = i.lock();
    EXPECT_EQ(held.size(), 1u);
    EXPECT_FALSE(e::enabled);
  }
  EXPECT_TRUE(e::enabled);
  EXPECT_EQ(e::take(), lines{});
  {
    const auto g = m.lock();
    rw.with_write_lock([] {});
  }
  EXPECT_EQ(e::take(), lines{"\"a\" acquired with \"d\" held, elsewhere the other way round: a -> d"});
}

TEST(LockOrder, TryingCannotDeadlock) {
  using e = env<4>;
  using k = classes<4>;
  const kernel_spin_lock<traits<4, k::a>> a;
  const rw_spin_lock<traits<4, k::b>> b;
  const ticket_spin_lock<traits<4, k::c>> c;
  a.with_lock([&] { b.with_write_lock([] {}); });
  b.with_write_lock([&] {
    ASSERT_TRUE(a.try_lock());
    EXPECT_FALSE(a.try_lock());
    EXPECT_EQ(e::held().size(), 2u);
    c.with_lock([] {}); // but this is after both
    a.unlock();
  });
  EXPECT_EQ(e::take(), lines{});
  EXPECT_FALSE(order<4>.has_seen(k::b, k::a));
  EXPECT_TRUE(order<4>.has_seen(k::a, k::c) && order<4>.has_seen(k::b, k::c));
  ASSERT_TRUE(b.try_read_lock());
  EXPECT_FALSE(b.try_write_lock());
  b.read_unlock();
  ASSERT_TRUE(c.try_lock());
  c.unlock();
  EXPECT_EQ(e::held().size(), 0u);
}

TEST(LockOrder, LocksOfOneClass) {
  using e = env<5>;
  using k = classes<5>;
  const reloco::array<kernel_spin_lock<traits<5, k::a>>, 2> a;
  const reloco::array<kernel_spin_lock<traits<5, k::queues>>, 3> q;
  const reloco::array<kernel_spin_lock<traits<5, k::any>>, 2> any;
  q[0].with_lock([&] { q[1].with_lock([&] { q[2].with_lock([] {}); }); });
  any[1].with_lock([&] { any[0].with_lock([] {}); });
  EXPECT_EQ(e::take(), lines{});
  a[0].with_lock([&] { a[1].with_lock([] {}); });
  a[0].with_lock([&] { a[1].with_lock([] {}); });
  EXPECT_EQ(e::take(), lines{"\"a\" acquired with another one of its class held"});
  q[1].with_lock([&] { q[0].with_lock([] {}); });
  EXPECT_EQ(e::take(), lines{"\"queues\" acquired with another one of its class held"});
  order<5>.acquiring(k::any, 100);
  order<5>.acquiring(k::any, 100);
  EXPECT_EQ(e::take(), lines{"\"any\" acquired by who holds it"});
  order<5>.releasing(100);
  order<5>.releasing(100);
  order<5>.releasing(100); // too often: the lock itself complains
  EXPECT_EQ(e::held().size(), 0u);
}

TEST(LockOrder, HandlersOfInterrupts) {
  using e = env<6>;
  using k = classes<6>;
  const kernel_spin_lock<traits<6, k::a>> a; // for handlers
  const kernel_spin_lock<traits<6, k::b>> b;
  const kernel_spin_lock<traits<6, k::c>> c;
  const auto quietly = [](const auto &lock, auto f) {
    const irq_guard<e> g;
    lock.with_lock(f);
  };
  e::interrupt([&] { a.with_lock([] {}); });
  quietly(a, [] {});
  b.with_lock([&] { c.with_lock([] {}); });
  EXPECT_EQ(e::take(), lines{});
  // a is held while b is waited for, whose holder can be interrupted by the handler, which waits for a.
  quietly(a, [&] { b.with_lock([] {}); });
  EXPECT_EQ(e::take(), lines{"\"b\" held with interrupts enabled, and a handler takes \"a\": a -> b"});
  a.with_lock([] {});
  EXPECT_EQ(e::take(), lines{"\"a\" held with interrupts enabled, and a handler takes \"a\": a"});
}

TEST(LockOrder, HandlersThatComeLater) {
  using e = env<7>;
  using k = classes<7>;
  const kernel_spin_lock<traits<7, k::a>> a;
  const kernel_spin_lock<traits<7, k::b>> b;
  const kernel_spin_lock<traits<7, k::c>> c;
  const kernel_spin_lock<traits<7, k::d>> d;
  {
    const irq_guard<e> g;
    a.with_lock([&] { b.with_lock([&] { c.with_lock([] {}); }); });
  }
  c.with_lock([] {});
  EXPECT_EQ(e::take(), lines{});
  // While d is held, which has nothing to do with it.
  d.with_lock([&] {
    e::interrupt([&] {
      EXPECT_FALSE(a.is_locked());
      if (a.try_lock()) // it would go on without it
        a.unlock();
    });
    EXPECT_EQ(e::take(), lines{});
    e::interrupt([&] { a.with_lock([] {}); });
  });
  EXPECT_EQ(e::take(), lines{"\"c\" held with interrupts enabled, and a handler takes \"a\": a -> c"});
}

TEST(LockOrder, NoRoom) {
  using e = env<8>;
  using k = classes<8>;
  for (std::uintptr_t i = 1; i <= 6; ++i)
    order<8>.acquiring(k::queues, i);
  EXPECT_EQ(e::take(), lines{"\"queues\" and more locks held than there is room for"});
  EXPECT_TRUE(order<8>.is_held(4));
  EXPECT_FALSE(order<8>.is_held(5));
  order<8>.expect_none_held();
  EXPECT_EQ(e::take(), lines{"\"queues\" still held where no lock may be"});
  for (std::uintptr_t i = 1; i <= 6; ++i) // the first one first
    order<8>.releasing(i);
  order<8>.expect_none_held();
  EXPECT_EQ(e::take(), lines{});

  static const lock_class one{"x"};
  struct in_array : lock_class {
    constexpr in_array() noexcept : lock_class("many") {}
  };
  static const reloco::array<in_array, 33> many{};
  for (std::size_t i = 0; i < many.size(); ++i) {
    order<8>.acquiring(many[i], 1);
    order<8>.releasing(1);
  }
  order<8>.acquiring(one, 1);
  EXPECT_FALSE(order<8>.is_held(1));
  EXPECT_EQ(e::take(), lines{"\"many\" not followed: more classes than there is room for"});
}

namespace {

/// Threads as CPUs, whose interrupts nobody disables.
struct smp {
  using flags_type = bool;
  static inline std::atomic<unsigned> reports{0};
  static flags_type hw_save_irqs() noexcept { return false; }
  static void hw_restore_irqs(flags_type) noexcept {}
  static bool irqs_enabled() noexcept { return false; }
  static bool in_interrupt() noexcept { return false; }
  static const held_locks<> &held() noexcept {
    static thread_local const held_locks<> h;
    return h;
  }
  static void report(const lock_order_report &) noexcept { ++reports; }
};
struct thread_owner {
  using owner_type = std::uintptr_t;
  static owner_type current_owner() noexcept {
    static thread_local char me;
    RELOCO_UNSAFE("only the address is used") { return reinterpret_cast<std::uintptr_t>(&me); }
  }
};
const lock_order<smp> smp_order;
const lock_class first_class{"first"}, second_class{"second"}, third_class{"third"};

} // namespace

TEST(LockOrder, OnManyCpus) {
  const kernel_spin_lock<ordered_traits<thread_owner, smp_order, first_class>> a;
  const ticket_spin_lock<ordered_traits<thread_owner, smp_order, second_class>> b;
  const kernel_spin_lock<ordered_traits<thread_owner, smp_order, third_class>> c;
  std::atomic<int> count{0};
  with_threads([&](scoped_threads &threads) {
    for (int t = 0; t < 4; ++t)
      threads.spawn([&a, &b, &c, &count]() noexcept {
        for (int i = 0; i < 2000; ++i) {
          a.with_lock([&] {
            b.with_lock([&] { count.store(count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); });
          });
          b.with_lock([&] { c.with_lock([] {}); });
        }
      });
  });
  EXPECT_EQ(count.load(), 8000);
  EXPECT_EQ(smp::reports, 0u);
  c.with_lock([&] { a.with_lock([] {}); });
  EXPECT_EQ(smp::reports, 1u);
}
