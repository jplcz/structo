// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Compiled with -fsanitize=thread. The races are what the test is about.

#include "kcsan_test_hooks.hpp"

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>

#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

struct block {
  RELOCO_UNSAFE("no owner type: a global is reached as a place here") std::uint8_t bytes[4096];
};
struct unprotected {
  int counter = 0;
  long long wide = 0;
  int guarded = 0;
  RELOCO_UNSAFE("no owner type: a global is reached as a place here") int apart[2] = { 0, 0 };
  volatile int device = 0;
  block from{}, to{};
};
RELOCO_UNSAFE("racing on this is the test") unprotected plain;
std::atomic<int> count{0};
std::atomic<bool> locked{false};

template <typename F> [[gnu::always_inline]] inline void times(const F &f) noexcept {
  for (int i = 0; i < 1000; ++i) {
    f();
    std::atomic_signal_fence(std::memory_order_seq_cst); // each round for itself
  }
}
struct holder {
  holder() noexcept {
    while (locked.exchange(true, std::memory_order_acquire))
      ;
  }
  ~holder() { locked.store(false, std::memory_order_release); }
};

void increment() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") { plain.counter = plain.counter + 1; }
  });
}
void look() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") {
      [[maybe_unused]] volatile int seen = 0;
      seen = plain.counter;
    }
  });
}
void look_too() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") {
      [[maybe_unused]] volatile int seen = 0;
      seen = plain.counter;
    }
  });
}
void write_wide() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") { plain.wide = 5; }
  });
}
void read_wide() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") {
      [[maybe_unused]] volatile int seen = 0;
      seen = static_cast<int>(plain.wide);
    }
  });
}
void with_lock() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") {
      const holder h;
      plain.guarded = plain.guarded + 1;
    }
  });
}
void count_up() noexcept {
  times([] { count.fetch_add(1, std::memory_order_relaxed); });
}
void write_around_atomic() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") { ::new (static_cast<void *>(&count)) std::atomic<int>(3); }
  });
}
void left() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") { plain.apart[0] = plain.apart[0] + 1; }
  });
}
void right() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") { plain.apart[1] = plain.apart[1] + 1; }
  });
}
void poke() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") { plain.device = 1; }
  });
}
void copy() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") {
      std::memcpy(static_cast<void *>(&plain.to), &plain.from, sizeof plain.to);
    }
  });
}
void touch_end() noexcept {
  times([] {
    RELOCO_UNSAFE("racing on this is the test") { plain.to.bytes[4095] = 1; }
  });
}

template <typename T> int atomics_of() noexcept {
  std::atomic<T> a{T{5}};
  const T low = static_cast<T>(~T{0});
  int step = 1;
  auto is = [&step, &a](T returned, T want, T now) {
    if (step > 0 && returned == want && a.load() == now)
      ++step;
    else if (step > 0)
      step = -step;
  };
  is(a.exchange(6), 5, 6);
  is(a.fetch_add(4), 6, 10);
  is(a.fetch_sub(3), 10, 7);
  is(a.fetch_and(5), 7, 5);
  is(a.fetch_or(8), 5, 13);
  is(a.fetch_xor(1), 13, 12);
  T want = 11;
  is(a.compare_exchange_strong(want, 1) ? 1 : 0, 0, 12);
  is(want, 12, 12);
  is(a.compare_exchange_strong(want, low) ? 1 : 0, 1, low);
  while (!a.compare_exchange_weak(want, 3))
    ;
  a.store(static_cast<T>(low - 1), std::memory_order_release);
  is(a.load(std::memory_order_acquire), static_cast<T>(low - 1), static_cast<T>(low - 1));
  RELOCO_UNSAFE("a is not used otherwise meanwhile") {
    T own = 6;
    is(__atomic_fetch_nand(&own, T{3}, __ATOMIC_ACQ_REL), 6, static_cast<T>(low - 1));
    if (own != static_cast<T>(~T{2}))
      return 100;
  }
  std::atomic_thread_fence(std::memory_order_seq_cst);
  return step > 0 ? 0 : -step;
}

} // namespace

const reloco::array<kcsan_targets::pair, 10> kcsan_targets::pairs{{
    {"two writers", increment, increment, " of 4 bytes"},
    {"reader and writer", look, increment, "read to 0x"},
    {"eight bytes", read_wide, write_wide, " of 8 bytes"},
    {"plain and atomic", write_around_atomic, count_up, "(atomic)"},
    {"copy", copy, touch_end, " of 1 bytes"},
    {"two readers", look, look_too, {}},
    {"lock", with_lock, with_lock, {}},
    {"atomic", count_up, count_up, {}},
    {"neighbours", left, right, {}},
    {"volatile", poke, poke, {}},
}};

int kcsan_targets::atomics() noexcept {
  if (const int e = atomics_of<std::uint8_t>())
    return 1000 + e;
  if (const int e = atomics_of<std::uint16_t>())
    return 2000 + e;
  if (const int e = atomics_of<std::uint32_t>())
    return 4000 + e;
  if (const int e = atomics_of<std::uint64_t>())
    return 8000 + e;
#if defined(__SIZEOF_INT128__) && defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16)
  __extension__ using wide = unsigned __int128;
  RELOCO_UNSAFE("a local variable") {
    alignas(16) wide v = 1;
    const wide big = wide{1} << 100;
    if (__sync_fetch_and_add(&v, big) != 1 || __sync_val_compare_and_swap(&v, big + 1, wide{9}) != big + 1 ||
        !__sync_bool_compare_and_swap(&v, wide{9}, big) || v != big)
      return 16000;
  }
#endif
  return 0;
}

bool kcsan_targets::memory() noexcept {
  RELOCO_UNSAFE("no other thread runs") {
    std::memset(static_cast<void *>(&plain.from), 7, sizeof plain.from);
    std::memcpy(static_cast<void *>(&plain.to), &plain.from, sizeof plain.to);
    plain.to.bytes[0] = 9;
    std::memmove(&plain.to.bytes[1], &plain.to.bytes[0], 4000);
    return plain.to.bytes[1] == 9 && plain.to.bytes[2] == 7 && plain.to.bytes[4095] == 7;
  }
}
