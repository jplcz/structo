// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file runtime/kcsan.hpp
 * @brief A data race detector for kernels, hypervisors and firmware built with `-fsanitize=thread`: a runtime that
 * watches memory as Linux's KCSAN does, and needs neither shadow memory nor to know about locks.
 *
 * The compiler announces every load and store. Of these the runtime picks one in some thousand, writes its address
 * to a small table, and lets the CPU wait a while. When another CPU, or an interrupt, touches the same bytes in that
 * time, one of both writes and not both are atomic, then nothing kept them apart: a data race. The one who waited
 * reports it, with both places in the code. It is called a sample for a reason: a race is found when it happens while
 * somebody looks, so let a test run for a while, on several CPUs.
 *
 * @code{.txt}
 * BUG: KCSAN: data-race at pc 0xffff800080012340 / pc 0xffff800080015678
 * write to 0xffff000001234560 of 4 bytes by 1 at pc 0xffff800080015678
 * read to 0xffff000001234560 of 4 bytes by 0 at pc 0xffff800080012340
 * value changed: 0x00000007 -> 0x00000008
 * @endcode
 *
 * ## Setup
 *
 * Put the handler definitions in exactly one `.cpp` file compiled **without** `-fsanitize=thread`:
 * @code
 * #include <structo/runtime/kcsan.hpp>
 *
 * struct kernel_kcsan_traits {
 *   // Required: what belongs to the thread that runs; in an interrupt, to the CPU. The same until either is left.
 *   static structo::rt::kcsan_context &context() noexcept { return in_interrupt() ? this_cpu().kcsan : self().kcsan; }
 *   // Required: waits, for some 10 to 100 microseconds. The longer, the more is found, and the slower it all gets.
 *   static void delay() noexcept { busy_wait_us(20); }
 *   // Required: one report; formatting it with {} gives the text above. Several CPUs can call it at a time.
 *   static void report(const structo::rt::kcsan_report &r) noexcept { microfmt::format_to(console_sink(), "{}\n", r); }
 *   // Optional: while false, nothing is checked. For the time before `context()` works.
 *   static bool enabled() noexcept { return kcsan_ready; }
 *   // Optional: a number for the reports' "by": the CPU, or the thread.
 *   static std::uint64_t current() noexcept { return cpu_id(); }
 *   // Optional (default 4000): about one access of so many is watched.
 *   static constexpr std::uint32_t watch_every = 4000;
 *   // Optional (default true): also reports when watched memory changed and nobody announced it: code without
 *   // instrumentation (assembly), or a device.
 *   static constexpr bool unknown_origin = true;
 *   // Optional (default true): `volatile` counts as atomic, as in Linux. False: as in C++, it does not.
 *   static constexpr bool volatile_is_atomic = true;
 *   // Optional (default false): every race, not only the first between the same two places.
 *   static constexpr bool multi_shot = false;
 * };
 *
 * STRUCTO_KCSAN_RUNTIME(kernel_kcsan_traits)
 * @endcode
 *
 * The rest of the image is compiled with `-fsanitize=thread` and
 *
 * - GCC: `--param tsan-distinguish-volatile=1 --param tsan-instrument-func-entry-exit=0 -Wno-tsan` (the warning is
 *   about fences, which ThreadSanitizer cannot use; here they make no difference)
 * - Clang: `-mllvm -tsan-distinguish-volatile=1 -mllvm -tsan-instrument-func-entry-exit=0 -mllvm
 *   -tsan-compound-read-before-write=1`. Its driver refuses `-fsanitize=thread` for 32-bit targets; write
 *   `-Xclang -fsanitize=thread` there.
 *
 * This works on every architecture. Compile the runtime with the same compiler as the rest. Without the volatile
 * option, `volatile` accesses are announced as plain ones, and races between them reported. `-fsanitize=thread`
 * excludes `-fsanitize=kernel-address`: make two builds.
 *
 * Do not instrument the image's `memcpy`, `memmove` and `memset`, what runs before the CPU can execute atomic
 * instructions, and the scheduler's innermost parts if `context()` depends on them.
 *
 * ## What is a race
 *
 * Two accesses to the same bytes, at least one a write, not both atomic: the rule of C++. A race can be harmless on
 * the machine at hand, and is still undefined behaviour. The usual cure is `std::atomic` with
 * `std::memory_order_relaxed`, which costs nothing.
 *
 * - `kcsan_ignore<Traits>` for a scope: what this thread or interrupt does there is not checked, as in the reader of a
 *   sequence lock, which looks later whether what it read was consistent.
 * - `kcsan_runtime<Traits>::assert_exclusive_writer(object)`: nobody else writes it now, not even atomically.
 *   `assert_exclusive_access(object)`: nobody else touches it. Both say what a lock or a protocol promises, and find
 *   out if it does not hold, which with atomics is no data race and yet a bug.
 *
 * ## Limits
 *
 * What does not happen at the same time is not found, nor are missing barriers: only accesses, not their order.
 * Accesses that share a `kcsan_context` are not checked against each other. 128-bit atomics are supported where the
 * CPU has an instruction for them, and so are 64-bit ones, unless `STRUCTO_KCSAN_ATOMIC64` is defined because the image
 * has functions for them (`__atomic_load_8` and so on).
 */

#include <cstddef>
#include <cstdint>
#include <microfmt/microfmt.hpp>
#include <reloco/array.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <type_traits>

#if defined(__clang__)
#define STRUCTO_KCSAN_NO_SANITIZE __attribute__((disable_sanitizer_instrumentation))
#elif defined(__GNUC__)
#define STRUCTO_KCSAN_NO_SANITIZE __attribute__((no_sanitize_thread))
#else
#define STRUCTO_KCSAN_NO_SANITIZE
#endif

#ifndef STRUCTO_KCSAN_WATCHPOINTS
/** @brief How many places can be watched at a time. At least the number of CPUs is a good choice. */
#define STRUCTO_KCSAN_WATCHPOINTS 64
#endif

#ifndef STRUCTO_KCSAN_REPORTED
/** @brief How many races are remembered, to report each of them once. Any further ones are always reported. */
#define STRUCTO_KCSAN_REPORTED 128
#endif

namespace structo::rt {

/** @brief One of the two accesses that raced. */
struct kcsan_access {
  std::uintptr_t address{0};
  std::size_t size{0};
  std::uintptr_t return_address{0}; ///< In the instrumented code.
  std::uint64_t by{0};              ///< `Traits::current()`.
  bool is_write{false};
  bool is_read{false}; ///< Both for `++x` and atomic operations that read and write.
  bool is_atomic{false};
  bool is_assert{false}; ///< `assert_exclusive_writer` or `assert_exclusive_access`; for the latter `is_write`.
};

/** @brief One finding, as handed to `Traits::report`. */
struct kcsan_report {
  kcsan_access watched{};     ///< By the one that reports.
  kcsan_access other{};       ///< Only if `has_other`.
  bool has_other{false};      ///< False: the memory changed, and nobody said who did it.
  bool has_values{false};     ///< For accesses of 1, 2, 4 or 8 bytes.
  std::uint64_t old_value{0}; ///< Before and after the wait.
  std::uint64_t new_value{0};
};

/** @brief What the detector keeps for a thread, or for the interrupts of a CPU. Zero-initialized memory will do. */
struct kcsan_context {
  std::uint32_t ignore{0}; ///< Not 0: nothing is checked.
  std::uint32_t skip{0};   ///< Accesses until the next that is watched.
  std::uint32_t random{0};
};

#if defined(__clang__) || defined(__GNUC__)

namespace detail {

template <typename T, typename = void> struct kcsan_has_enabled : std::false_type {};
template <typename T>
struct kcsan_has_enabled<T, std::void_t<decltype(static_cast<bool>(T::enabled()))>> : std::true_type {};
template <typename T, typename = void> struct kcsan_has_current : std::false_type {};
template <typename T>
struct kcsan_has_current<T, std::void_t<decltype(static_cast<std::uint64_t>(T::current()))>> : std::true_type {};
template <typename T, typename = void> struct kcsan_watch_every : std::integral_constant<std::uint32_t, 4000> {};
template <typename T>
struct kcsan_watch_every<T, std::void_t<decltype(T::watch_every)>>
    : std::integral_constant<std::uint32_t, T::watch_every> {};
template <typename T, typename = void> struct kcsan_unknown_origin : std::true_type {};
template <typename T>
struct kcsan_unknown_origin<T, std::void_t<decltype(T::unknown_origin)>>
    : std::integral_constant<bool, T::unknown_origin> {};
template <typename T, typename = void> struct kcsan_volatile_is_atomic : std::true_type {};
template <typename T>
struct kcsan_volatile_is_atomic<T, std::void_t<decltype(T::volatile_is_atomic)>>
    : std::integral_constant<bool, T::volatile_is_atomic> {};
template <typename T, typename = void> struct kcsan_multi_shot : std::false_type {};
template <typename T>
struct kcsan_multi_shot<T, std::void_t<decltype(T::multi_shot)>> : std::integral_constant<bool, T::multi_shot> {};

/** The type the compiler's calls have for atomics of @p Bits. Where registers are wider, a caller relies on how the
 * callee fills the rest: Clang expects a sign, GCC zeros. */
template <int Bits> struct kcsan_word_of;
#if defined(__clang__)
template <> struct kcsan_word_of<8> {
  using type = signed char;
};
template <> struct kcsan_word_of<16> {
  using type = short;
};
template <> struct kcsan_word_of<32> {
  using type = int;
};
template <> struct kcsan_word_of<64> {
  typedef long long type __attribute__((aligned(8)));
}; // on i386 too
#else
template <> struct kcsan_word_of<8> {
  using type = unsigned char;
};
template <> struct kcsan_word_of<16> {
  using type = unsigned short;
};
template <> struct kcsan_word_of<32> {
  using type = unsigned int;
};
template <> struct kcsan_word_of<64> {
  typedef unsigned long long type __attribute__((aligned(8)));
}; // on i386 too
#endif
template <int Bits> using kcsan_word = typename kcsan_word_of<Bits>::type;

/**
 * @brief A place in the table. `state` is a count of its uses and one of the phases below.
 *
 * These are no `std::atomic`: its functions could be shared with instrumented code, which would call the runtime from
 * the runtime.
 */
struct alignas(64) kcsan_watchpoint {
  static constexpr std::uint32_t idle = 0;      // nobody's
  static constexpr std::uint32_t setup = 1;     // the watcher fills in what it watches
  static constexpr std::uint32_t armed = 2;     // everybody compares with it
  static constexpr std::uint32_t filling = 3;   // one that raced fills in `other`
  static constexpr std::uint32_t ready = 4;     // `other` is there
  static constexpr std::uint32_t abandoned = 5; // the watcher did not wait for `other`
  static constexpr std::uint32_t phases = 7;

  std::uint32_t state{0};
  std::uintptr_t address{0};
  std::size_t size{0};
  std::uint32_t is_write{0};
  kcsan_access other{};
};

} // namespace detail

/**
 * @brief The runtime: compiler entry points (via `STRUCTO_KCSAN_RUNTIME`), and what code can say about itself. All
 * members are static; see the file documentation for `Traits`.
 */
template <typename Traits> class kcsan_runtime {
public:
  /** @brief What an access is, as bits. */
  static constexpr unsigned write = 1, read = 2, atomic = 4, assertion = 8;
  /** @brief What a `volatile` access counts as. */
  static constexpr unsigned volatile_kind = detail::kcsan_volatile_is_atomic<Traits>::value ? atomic : 0;

  /**
   * @brief Compares an access with what others watch, and now and then watches it.
   *
   * For what the compiler does not announce: assembly, or a buffer given to a device. It may read the memory, which
   * therefore must be there.
   */
  RELOCO_UNSAFE("the caller's address and size are those of memory it may read")
  STRUCTO_KCSAN_NO_SANITIZE static void check(std::uintptr_t address, std::size_t size, unsigned kind,
                                              std::uintptr_t return_address) noexcept {
    if constexpr (detail::kcsan_has_enabled<Traits>::value) {
      if (!Traits::enabled())
        return;
    }
    kcsan_context &self = Traits::context();
    if (self.ignore != 0 || size == 0)
      return;
    const std::uintptr_t last = size - 1 > ~address ? ~std::uintptr_t{0} : address + (size - 1);
    // A watched range may begin on the page before, and never is larger than one.
    const std::uintptr_t first_page = (address >> page_bits) - 1;
    const std::uintptr_t pages = reloco::saturating_sum((last >> page_bits) - (address >> page_bits), 2U);
    const std::uintptr_t n = pages < slots ? pages : slots;
    for (std::uintptr_t i = 0; i < n; ++i) {
      const std::size_t slot = static_cast<std::size_t>((first_page + i) % slots);
      if (hit(place(slot), address, last, size, kind, return_address))
        return;
    }
    // One atomic access after another is no race; one that meets a plain access finds that one's watchpoint.
    if ((kind & (atomic | assertion)) == atomic)
      return;
    if ((kind & assertion) == 0 && self.skip != 0) {
      --self.skip;
      return;
    }
    watch(self, address, size, kind, return_address);
  }

  /** @brief Reports if another thread writes @p object while somebody looks, atomically or not. */
  template <typename T>
  STRUCTO_KCSAN_NO_SANITIZE RELOCO_NOINLINE static void assert_exclusive_writer(const T &object) noexcept {
    RELOCO_UNSAFE("a reference is to memory that is there") {
      check(reinterpret_cast<std::uintptr_t>(&object), sizeof(T), read | assertion, here());
    }
  }
  /** @brief Reports if another thread reads or writes @p object while somebody looks, atomically or not. */
  template <typename T>
  STRUCTO_KCSAN_NO_SANITIZE RELOCO_NOINLINE static void assert_exclusive_access(const T &object) noexcept {
    RELOCO_UNSAFE("a reference is to memory that is there") {
      check(reinterpret_cast<std::uintptr_t>(&object), sizeof(T), write | assertion, here());
    }
  }

  /** @brief Races found so far, those reported before not counted again. */
  STRUCTO_KCSAN_NO_SANITIZE [[nodiscard]] static std::uint32_t count() noexcept {
    RELOCO_UNSAFE("a static variable's address is valid") { return load(&races_); }
  }

private:
  using watchpoint = detail::kcsan_watchpoint;
  static constexpr unsigned page_bits = 12;
  static constexpr std::size_t page = std::size_t{1} << page_bits;
  static constexpr std::size_t slots = STRUCTO_KCSAN_WATCHPOINTS;
  static constexpr std::size_t remembered = STRUCTO_KCSAN_REPORTED;
  static_assert(slots >= 3 && (slots & (slots - 1)) == 0, "a power of two");

  // ---- the shared table, through the compiler's own atomic operations ----

  template <typename T> [[gnu::always_inline]] STRUCTO_KCSAN_NO_SANITIZE static T load(const T *from) noexcept {
    RELOCO_UNSAFE("it points into the static tables below") { return __atomic_load_n(from, __ATOMIC_ACQUIRE); }
  }
  template <typename T> [[gnu::always_inline]] STRUCTO_KCSAN_NO_SANITIZE static void store(T *to, T value) noexcept {
    RELOCO_UNSAFE("it points into the static tables below") { __atomic_store_n(to, value, __ATOMIC_RELEASE); }
  }
  template <typename T>
  [[gnu::always_inline]] STRUCTO_KCSAN_NO_SANITIZE static bool swap(T *at, T from, T to) noexcept {
    RELOCO_UNSAFE("it points into the static tables below") {
      return __atomic_compare_exchange_n(at, &from, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
  }
  [[gnu::always_inline]] STRUCTO_KCSAN_NO_SANITIZE static watchpoint *place(std::size_t slot) noexcept {
    RELOCO_UNSAFE("slot is below `slots`; only the owner of the phase writes the plain members") {
      return &table_[slot];
    }
  }
  [[gnu::always_inline]] STRUCTO_KCSAN_NO_SANITIZE static std::uintptr_t here() noexcept {
    RELOCO_UNSAFE("the frame of a function is there while it runs") {
      return reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    }
  }
  STRUCTO_KCSAN_NO_SANITIZE static std::uint64_t who() noexcept {
    if constexpr (detail::kcsan_has_current<Traits>::value)
      return static_cast<std::uint64_t>(Traits::current());
    else
      return 0;
  }
  STRUCTO_KCSAN_NO_SANITIZE static void describe(kcsan_access *a, std::uintptr_t address, std::size_t size,
                                                 unsigned kind, std::uintptr_t return_address) noexcept {
    RELOCO_UNSAFE("it is the caller's") {
      a->address = address;
      a->size = size;
      a->return_address = return_address;
      a->by = who();
      a->is_write = (kind & write) != 0;
      a->is_read = (kind & read) != 0;
      a->is_atomic = (kind & atomic) != 0;
      a->is_assert = (kind & assertion) != 0;
    }
  }

  /** If somebody watches what is accessed, tells them. */
  [[gnu::always_inline]] STRUCTO_KCSAN_NO_SANITIZE static bool hit(watchpoint *w, std::uintptr_t address,
                                                                   std::uintptr_t last, std::size_t size, unsigned kind,
                                                                   std::uintptr_t return_address) noexcept {
    RELOCO_UNSAFE("w is a place of the static table") {
      const std::uint32_t state = load(&w->state);
      if ((state & watchpoint::phases) != watchpoint::armed)
        return false;
      const std::uintptr_t from = load(&w->address);
      const std::uintptr_t to = reloco::saturating_sum(from, load(&w->size) - 1U);
      if (last < from || to < address || ((kind & write) == 0 && load(&w->is_write) == 0))
        return false;
      return answer(w, state, address, size, kind, return_address);
    }
  }
  STRUCTO_KCSAN_NO_SANITIZE RELOCO_NOINLINE static bool answer(watchpoint *w, std::uint32_t state,
                                                               std::uintptr_t address, std::size_t size, unsigned kind,
                                                               std::uintptr_t return_address) noexcept {
    RELOCO_UNSAFE("w is a place of the static table, and `other` this thread's while the phase is `filling`") {
      // The count in `state` makes sure that all that was compared belonged together.
      if (!swap(&w->state, state, phase(state, watchpoint::filling)))
        return false;
      describe(&w->other, address, size, kind, return_address);
      if (!swap(&w->state, phase(state, watchpoint::filling), phase(state, watchpoint::ready)))
        free_again(w, state);
      return true;
    }
  }

  STRUCTO_KCSAN_NO_SANITIZE static constexpr std::uint32_t phase(std::uint32_t state, std::uint32_t p) noexcept {
    return (state & ~watchpoint::phases) | p;
  }
  STRUCTO_KCSAN_NO_SANITIZE static void free_again(watchpoint *w, std::uint32_t state) noexcept {
    RELOCO_UNSAFE("w is a place of the static table") {
      store(&w->state, phase(state + watchpoint::phases + 1, watchpoint::idle));
    }
  }

  STRUCTO_KCSAN_NO_SANITIZE RELOCO_NOINLINE static void watch(kcsan_context &self, std::uintptr_t address,
                                                              std::size_t size, unsigned kind,
                                                              std::uintptr_t return_address) noexcept {
    const std::uint32_t r = random(self);
    constexpr std::uint32_t every = detail::kcsan_watch_every<Traits>::value;
    static_assert(every >= 1);
    self.skip = every / 2 + r % every; // about `every` on average, and never in step with a loop
    // Of a large copy, one page.
    std::uintptr_t start = address;
    std::size_t length = size;
    if (size > page) {
      start = address + (r / every) % (size - page + 1);
      length = page;
    }
    watchpoint *const w = place(static_cast<std::size_t>((start >> page_bits) % slots));
    std::uint32_t idle = 0;
    RELOCO_UNSAFE("w is a place of the static table, and this thread's until it is `armed`") {
      idle = load(&w->state);
      if ((idle & watchpoint::phases) != watchpoint::idle || !swap(&w->state, idle, phase(idle, watchpoint::setup)))
        return; // somebody else watches something near
      store(&w->address, start);
      store(&w->size, length);
      store(&w->is_write, static_cast<std::uint32_t>(kind & write));
    }
    ++self.ignore;
    const std::uint64_t before = value(start, length);
    RELOCO_UNSAFE("w is a place of the static table") { store(&w->state, phase(idle, watchpoint::armed)); }
    Traits::delay();
    const std::uint64_t after = value(start, length);
    bool alone = false;
    RELOCO_UNSAFE("w is a place of the static table") {
      alone = swap(&w->state, phase(idle, watchpoint::armed), phase(idle, watchpoint::setup));
      if (alone)
        free_again(w, idle);
    }
    if (!alone)
      tell(w, start, length, kind, return_address, before, after);
    else if (detail::kcsan_unknown_origin<Traits>::value && before != after)
      tell(nullptr, start, length, kind, return_address, before, after);
    --self.ignore;
  }

  /** Reports; @p w, if any, is where the other left word, and is free afterwards. */
  STRUCTO_KCSAN_NO_SANITIZE RELOCO_NOINLINE static void tell(watchpoint *w, std::uintptr_t address, std::size_t size,
                                                             unsigned kind, std::uintptr_t return_address,
                                                             std::uint64_t before, std::uint64_t after) noexcept {
    kcsan_report r{};
    describe(&r.watched, address, size, kind, return_address);
    r.has_values = size <= 8 && (size & (size - 1)) == 0;
    r.old_value = before;
    r.new_value = after;
    if (w != nullptr) {
      RELOCO_UNSAFE("a watchpoint of the static table, and this is its owner") {
        const std::uint32_t state = load(&w->state);
        // It has a dozen instructions left. If they do not come, it was interrupted, perhaps by this very thread.
        for (std::uint32_t tries = 0; tries < 1'000'000 && load(&w->state) == phase(state, watchpoint::filling);
             ++tries)
          ;
        if (swap(&w->state, phase(state, watchpoint::filling), phase(state, watchpoint::abandoned))) {
          count_one();
          return; // it frees the place
        }
        r.has_other = true;
        r.other = w->other;
        free_again(w, state);
      }
    }
    if (!detail::kcsan_multi_shot<Traits>::value && !is_new(return_address ^ (r.other.return_address * 31)))
      return;
    count_one();
    Traits::report(r);
  }
  STRUCTO_KCSAN_NO_SANITIZE static void count_one() noexcept {
    RELOCO_UNSAFE("a static variable's address is valid") { __atomic_fetch_add(&races_, 1U, __ATOMIC_RELAXED); }
  }

  /** Whether the race between two places in the code, together @p pair, was not seen before. */
  STRUCTO_KCSAN_NO_SANITIZE static bool is_new(std::uintptr_t pair) noexcept {
    RELOCO_UNSAFE("i is below the size of the static table") {
      for (std::size_t i = 0; i < remembered; ++i) {
        const std::uintptr_t known = load(&reported_[i]);
        if (known == pair)
          return false;
        if (known == 0 && swap(&reported_[i], known, pair))
          return true;
        if (known == 0 && load(&reported_[i]) == pair)
          return false;
      }
    }
    return true;
  }

  /** The memory as a number, for sizes that can be one, else 0. */
  STRUCTO_KCSAN_NO_SANITIZE static std::uint64_t value(std::uintptr_t address, std::size_t size) noexcept {
    if (size > 8 || (size & (size - 1)) != 0)
      return 0;
    std::uint64_t v = 0;
    RELOCO_UNSAFE("the instrumented code is about to access this memory, or did") {
      // By bytes unless the CPU can do it at once: a torn value is still one that changed.
      if (address % size == 0 && size == 4)
        return *reinterpret_cast<const volatile std::uint32_t *>(address);
      if (address % size == 0 && size == 2)
        return *reinterpret_cast<const volatile std::uint16_t *>(address);
      if (address % size == 0 && size == sizeof(std::uintptr_t))
        return *reinterpret_cast<const volatile std::uintptr_t *>(address);
      for (std::size_t i = 0; i < size; ++i) {
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        const std::size_t shift = (size - 1 - i) * 8;
#else
        const std::size_t shift = i * 8;
#endif
        v |= std::uint64_t{*reinterpret_cast<const volatile std::uint8_t *>(address + i)} << shift;
      }
    }
    return v;
  }

  STRUCTO_KCSAN_NO_SANITIZE static std::uint32_t random(kcsan_context &self) noexcept {
    std::uint32_t x = self.random;
    if (x == 0) // different for each context
      x = static_cast<std::uint32_t>((reinterpret_cast<std::uintptr_t>(&self) >> 4) * 2654435761U) | 1U;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    self.random = x;
    return x;
  }

  RELOCO_UNSAFE("indexed modulo its size; no owner type, whose functions instrumented code could share")
  static inline watchpoint table_[slots]{};
  RELOCO_UNSAFE("indexed below its size")
  static inline std::uintptr_t reported_[remembered]{};
  static inline std::uint32_t races_{0};
};

/** @brief While it lives, what this thread or interrupt does is not checked. For races that are meant to be. */
template <typename Traits> class kcsan_ignore {
public:
  STRUCTO_KCSAN_NO_SANITIZE kcsan_ignore() noexcept { ++Traits::context().ignore; }
  STRUCTO_KCSAN_NO_SANITIZE ~kcsan_ignore() { --Traits::context().ignore; }
  kcsan_ignore(const kcsan_ignore &) = delete;
  kcsan_ignore &operator=(const kcsan_ignore &) = delete;
};

#endif

} // namespace structo::rt

namespace microfmt {

/** @brief The multi-line report (no trailing newline). */
template <> struct formatter<structo::rt::kcsan_report> {
  constexpr void parse(format_parse_context &) noexcept {}

  STRUCTO_KCSAN_NO_SANITIZE void format(const structo::rt::kcsan_report &r, const sink &out) const noexcept {
    out.write(r.watched.is_assert || (r.has_other && r.other.is_assert) ? "BUG: KCSAN: assert: race at pc "
                                                                        : "BUG: KCSAN: data-race at pc ");
    microfmt::format_to(out, "{:#x}", r.watched.return_address);
    if (r.has_other) {
      microfmt::format_to(out, " / pc {:#x}\n", r.other.return_address);
      line(r.other, out);
    } else {
      out.write("\nrace of unknown origin, with");
    }
    out.put('\n');
    line(r.watched, out);
    if (r.has_values && r.old_value != r.new_value) {
      const int digits = static_cast<int>(r.watched.size * 2);
      out.write("\nvalue changed: 0x");
      microfmt::detail::format_unsigned<microfmt::detail::radix::hex>(out, r.old_value, false, digits);
      out.write(" -> 0x");
      microfmt::detail::format_unsigned<microfmt::detail::radix::hex>(out, r.new_value, false, digits);
    }
  }

private:
  STRUCTO_KCSAN_NO_SANITIZE static void line(const structo::rt::kcsan_access &a, const sink &out) noexcept {
    if (a.is_assert)
      out.write(a.is_write ? "assert no accesses" : "assert no writes");
    else
      microfmt::format_to(out, "{}{}", a.is_write ? (a.is_read ? "read-write" : "write") : "read",
                          a.is_atomic ? " (atomic)" : "");
    microfmt::format_to(out, " to {:#x} of {} bytes by {} at pc {:#x}", a.address, a.size, a.by, a.return_address);
  }
};

} // namespace microfmt

// The compiler calls these (Rust's `unsafe extern "C" fn`).
#define STRUCTO_DETAIL_KCSAN_ENTRY                                                                                     \
  RELOCO_UNSAFE_ATTR("a compiler ABI symbol, defined once in the image")                                               \
  RELOCO_UNSAFE("the arguments name the caller's own memory")                                                          \
  STRUCTO_KCSAN_NO_SANITIZE

#define STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, n, kind)                                                                 \
  ::structo::rt::kcsan_runtime<Traits>::check(reinterpret_cast<std::uintptr_t>(a), n, kind,                            \
                                              reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)))

#define STRUCTO_DETAIL_KCSAN_ACCESS(Traits, name, n, kind)                                                             \
  STRUCTO_DETAIL_KCSAN_ENTRY void __tsan_##name(void *a) noexcept {                                                    \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, n, kind);                                                                  \
    }                                                                                                                  \
  }

#define STRUCTO_DETAIL_KCSAN_SIZED(Traits, n)                                                                          \
  STRUCTO_DETAIL_KCSAN_ACCESS(Traits, read##n, n, rt::read)                                                            \
  STRUCTO_DETAIL_KCSAN_ACCESS(Traits, write##n, n, rt::write)                                                          \
  STRUCTO_DETAIL_KCSAN_ACCESS(Traits, read_write##n, n, rt::read | rt::write)                                          \
  STRUCTO_DETAIL_KCSAN_ACCESS(Traits, unaligned_read##n, n, rt::read)                                                  \
  STRUCTO_DETAIL_KCSAN_ACCESS(Traits, unaligned_write##n, n, rt::write)                                                \
  STRUCTO_DETAIL_KCSAN_ACCESS(Traits, unaligned_read_write##n, n, rt::read | rt::write)                                \
  STRUCTO_DETAIL_KCSAN_ACCESS(Traits, volatile_read##n, n, rt::read | rt::volatile_kind)                               \
  STRUCTO_DETAIL_KCSAN_ACCESS(Traits, volatile_write##n, n, rt::write | rt::volatile_kind)                             \
  STRUCTO_DETAIL_KCSAN_ACCESS(Traits, unaligned_volatile_read##n, n, rt::read | rt::volatile_kind)                     \
  STRUCTO_DETAIL_KCSAN_ACCESS(Traits, unaligned_volatile_write##n, n, rt::write | rt::volatile_kind)

// The compiler replaces atomic operations by these calls. They are done with the strongest order: an order that is
// no constant would be compiled to that anyway.
#define STRUCTO_DETAIL_KCSAN_RMW(Traits, bits, T, op)                                                                  \
  STRUCTO_DETAIL_KCSAN_ENTRY T __tsan_atomic##bits##_fetch_##op(volatile T *a, T v, int) noexcept {                    \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, bits / 8, rt::read | rt::write | rt::atomic);                              \
      return __atomic_fetch_##op(a, v, __ATOMIC_SEQ_CST);                                                              \
    }                                                                                                                  \
  }
#define STRUCTO_DETAIL_KCSAN_CAS(Traits, bits, T, name, weak)                                                          \
  STRUCTO_DETAIL_KCSAN_ENTRY int __tsan_atomic##bits##_compare_exchange_##name(volatile T *a, T *expected, T v, int,   \
                                                                               int) noexcept {                         \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, bits / 8, rt::read | rt::write | rt::atomic);                              \
      return __atomic_compare_exchange_n(a, expected, v, weak, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;            \
    }                                                                                                                  \
  }
#define STRUCTO_DETAIL_KCSAN_ATOMIC(Traits, bits, T)                                                                   \
  STRUCTO_DETAIL_KCSAN_ENTRY T __tsan_atomic##bits##_load(const volatile T *a, int) noexcept {                         \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, bits / 8, rt::read | rt::atomic);                                          \
      return __atomic_load_n(a, __ATOMIC_SEQ_CST);                                                                     \
    }                                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_ENTRY void __tsan_atomic##bits##_store(volatile T *a, T v, int) noexcept {                      \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, bits / 8, rt::write | rt::atomic);                                         \
      __atomic_store_n(a, v, __ATOMIC_SEQ_CST);                                                                        \
    }                                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_ENTRY T __tsan_atomic##bits##_exchange(volatile T *a, T v, int) noexcept {                      \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, bits / 8, rt::read | rt::write | rt::atomic);                              \
      return __atomic_exchange_n(a, v, __ATOMIC_SEQ_CST);                                                              \
    }                                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_RMW(Traits, bits, T, add)                                                                       \
  STRUCTO_DETAIL_KCSAN_RMW(Traits, bits, T, sub)                                                                       \
  STRUCTO_DETAIL_KCSAN_RMW(Traits, bits, T, and)                                                                       \
  STRUCTO_DETAIL_KCSAN_RMW(Traits, bits, T, or)                                                                        \
  STRUCTO_DETAIL_KCSAN_RMW(Traits, bits, T, xor)                                                                       \
  STRUCTO_DETAIL_KCSAN_RMW(Traits, bits, T, nand)                                                                      \
  STRUCTO_DETAIL_KCSAN_CAS(Traits, bits, T, strong, false)                                                             \
  STRUCTO_DETAIL_KCSAN_CAS(Traits, bits, T, weak, true)                                                                \
  STRUCTO_DETAIL_KCSAN_ENTRY T __tsan_atomic##bits##_compare_exchange_val(volatile T *a, T expected, T v, int,         \
                                                                          int) noexcept {                              \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, bits / 8, rt::read | rt::write | rt::atomic);                              \
      (void)__atomic_compare_exchange_n(a, &expected, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);                   \
      return expected;                                                                                                 \
    }                                                                                                                  \
  }

#if __GCC_ATOMIC_LLONG_LOCK_FREE == 2 || defined(STRUCTO_KCSAN_ATOMIC64)
#define STRUCTO_DETAIL_KCSAN_64(Traits) STRUCTO_DETAIL_KCSAN_ATOMIC(Traits, 64, ::structo::rt::detail::kcsan_word<64>)
#else
#define STRUCTO_DETAIL_KCSAN_64(Traits)
#endif

#if defined(__SIZEOF_INT128__) && defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16)
namespace structo::rt::detail {
__extension__ typedef unsigned __int128 kcsan_u128;
} // namespace structo::rt::detail
// All by compare and swap, which is an instruction; the other builtins would need libatomic.
#define STRUCTO_DETAIL_KCSAN_128_OP(Traits, ret, name, args, kind, next)                                               \
  STRUCTO_DETAIL_KCSAN_ENTRY ret __tsan_atomic128_##name args noexcept {                                               \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, 16, kind);                                                                 \
      ::structo::rt::detail::kcsan_u128 now = 0;                                                                       \
      for (;;) {                                                                                                       \
        const ::structo::rt::detail::kcsan_u128 seen = __sync_val_compare_and_swap(a, now, next);                      \
        if (seen == now)                                                                                               \
          return static_cast<ret>(now);                                                                                \
        now = seen;                                                                                                    \
      }                                                                                                                \
    }                                                                                                                  \
  }
#define STRUCTO_DETAIL_KCSAN_128(Traits)                                                                               \
  STRUCTO_DETAIL_KCSAN_128_OP(Traits, ::structo::rt::detail::kcsan_u128, load,                                         \
                              (volatile ::structo::rt::detail::kcsan_u128 * a, int), rt::read | rt::atomic, now)       \
  STRUCTO_DETAIL_KCSAN_128_OP(                                                                                         \
      Traits, void, store, (volatile ::structo::rt::detail::kcsan_u128 * a, ::structo::rt::detail::kcsan_u128 v, int), \
      rt::write | rt::atomic, v)                                                                                       \
  STRUCTO_DETAIL_KCSAN_128_RMW(Traits, exchange, v)                                                                    \
  STRUCTO_DETAIL_KCSAN_128_RMW(Traits, fetch_add, now + v)                                                             \
  STRUCTO_DETAIL_KCSAN_128_RMW(Traits, fetch_sub, now - v)                                                             \
  STRUCTO_DETAIL_KCSAN_128_RMW(Traits, fetch_and, now &v)                                                              \
  STRUCTO_DETAIL_KCSAN_128_RMW(Traits, fetch_or, now | v)                                                              \
  STRUCTO_DETAIL_KCSAN_128_RMW(Traits, fetch_xor, now ^ v)                                                             \
  STRUCTO_DETAIL_KCSAN_128_RMW(Traits, fetch_nand, ~(now & v))                                                         \
  STRUCTO_DETAIL_KCSAN_ENTRY ::structo::rt::detail::kcsan_u128 __tsan_atomic128_compare_exchange_val(                  \
      volatile ::structo::rt::detail::kcsan_u128 *a, ::structo::rt::detail::kcsan_u128 expected,                       \
      ::structo::rt::detail::kcsan_u128 v, int, int) noexcept {                                                        \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, 16, rt::read | rt::write | rt::atomic);                                    \
      return __sync_val_compare_and_swap(a, expected, v);                                                              \
    }                                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_128_CAS(Traits, strong)                                                                         \
  STRUCTO_DETAIL_KCSAN_128_CAS(Traits, weak)
#define STRUCTO_DETAIL_KCSAN_128_RMW(Traits, name, next)                                                               \
  STRUCTO_DETAIL_KCSAN_128_OP(                                                                                         \
      Traits, ::structo::rt::detail::kcsan_u128, name,                                                                 \
      (volatile ::structo::rt::detail::kcsan_u128 * a, ::structo::rt::detail::kcsan_u128 v, int),                      \
      rt::read | rt::write | rt::atomic, next)
#define STRUCTO_DETAIL_KCSAN_128_CAS(Traits, name)                                                                     \
  STRUCTO_DETAIL_KCSAN_ENTRY int __tsan_atomic128_compare_exchange_##name(                                             \
      volatile ::structo::rt::detail::kcsan_u128 *a, ::structo::rt::detail::kcsan_u128 *expected,                      \
      ::structo::rt::detail::kcsan_u128 v, int, int) noexcept {                                                        \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, 16, rt::read | rt::write | rt::atomic);                                    \
      const ::structo::rt::detail::kcsan_u128 want = *expected;                                                        \
      const ::structo::rt::detail::kcsan_u128 seen = __sync_val_compare_and_swap(a, want, v);                          \
      *expected = seen;                                                                                                \
      return seen == want ? 1 : 0;                                                                                     \
    }                                                                                                                  \
  }
#else
#define STRUCTO_DETAIL_KCSAN_128(Traits)
#endif

#if defined(__clang__) || defined(__GNUC__)
/**
 * @brief Defines every `__tsan_*` function the compiler calls under `-fsanitize=thread`, routed to
 * `structo::rt::kcsan_runtime<Traits>`. Expand once, at namespace scope, in a translation unit compiled without
 * `-fsanitize=thread`.
 */
#define STRUCTO_KCSAN_RUNTIME(Traits)                                                                                  \
  extern "C" {                                                                                                         \
  STRUCTO_DETAIL_KCSAN_SIZED(Traits, 1)                                                                                \
  STRUCTO_DETAIL_KCSAN_SIZED(Traits, 2)                                                                                \
  STRUCTO_DETAIL_KCSAN_SIZED(Traits, 4)                                                                                \
  STRUCTO_DETAIL_KCSAN_SIZED(Traits, 8)                                                                                \
  STRUCTO_DETAIL_KCSAN_SIZED(Traits, 16)                                                                               \
  STRUCTO_DETAIL_KCSAN_ACCESS(Traits, vptr_read, sizeof(void *), rt::read)                                             \
  STRUCTO_DETAIL_KCSAN_ENTRY void __tsan_vptr_update(void **a, void *v) noexcept {                                     \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      if (*a != v) /* a destructor often sets it to what it was */                                                     \
        STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, sizeof(void *), rt::write);                                              \
    }                                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_ENTRY void __tsan_read_range(void *a, std::size_t n) noexcept {                                 \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, n, rt::read);                                                              \
    }                                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_ENTRY void __tsan_write_range(void *a, std::size_t n) noexcept {                                \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, a, n, rt::write);                                                             \
    }                                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_ENTRY void *__tsan_memcpy(void *d, const void *s, std::size_t n) noexcept {                     \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, d, n, rt::write);                                                             \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, s, n, rt::read);                                                              \
      return __builtin_memcpy(d, s, n);                                                                                \
    }                                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_ENTRY void *__tsan_memmove(void *d, const void *s, std::size_t n) noexcept {                    \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, d, n, rt::write);                                                             \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, s, n, rt::read);                                                              \
      return __builtin_memmove(d, s, n);                                                                               \
    }                                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_ENTRY void *__tsan_memset(void *d, int c, std::size_t n) noexcept {                             \
    using rt = ::structo::rt::kcsan_runtime<Traits>;                                                                   \
    RELOCO_UNSAFE("the compiler's call stands for an access that the caller makes") {                                  \
      STRUCTO_DETAIL_KCSAN_CHECK(Traits, d, n, rt::write);                                                             \
      return __builtin_memset(d, c, n);                                                                                \
    }                                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_ATOMIC(Traits, 8, ::structo::rt::detail::kcsan_word<8>)                                         \
  STRUCTO_DETAIL_KCSAN_ATOMIC(Traits, 16, ::structo::rt::detail::kcsan_word<16>)                                       \
  STRUCTO_DETAIL_KCSAN_ATOMIC(Traits, 32, ::structo::rt::detail::kcsan_word<32>)                                       \
  STRUCTO_DETAIL_KCSAN_64(Traits)                                                                                      \
  STRUCTO_DETAIL_KCSAN_128(Traits)                                                                                     \
  STRUCTO_DETAIL_KCSAN_ENTRY void __tsan_atomic_thread_fence(int) noexcept {                                           \
    __atomic_thread_fence(__ATOMIC_SEQ_CST);                                                                           \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_ENTRY void __tsan_atomic_signal_fence(int) noexcept {                                           \
    __atomic_signal_fence(__ATOMIC_SEQ_CST);                                                                           \
  }                                                                                                                    \
  STRUCTO_DETAIL_KCSAN_ENTRY void __tsan_func_entry(void *) noexcept {}                                                \
  STRUCTO_DETAIL_KCSAN_ENTRY void __tsan_func_exit() noexcept {}                                                       \
  STRUCTO_DETAIL_KCSAN_ENTRY void __tsan_init() noexcept {}                                                            \
  }
#else
#define STRUCTO_KCSAN_RUNTIME(Traits)
#endif
