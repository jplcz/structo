// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file profiler.hpp
 * @brief `structo::debug::profiler`: where a kernel spends its time. A timer interrupt looks at what it interrupted,
 * and the calls that led there are counted.
 *
 * @code
 * using profiler = structo::debug::profiler<structo::debug::gdb_arm64, 24>;     // up to 24 calls deep
 * static reloco::array<profiler::cpu, 4> cpus;                                 // one for each CPU
 * static reloco::array<profiler::stack, 4 * 1024> stacks;                      // different stacks, for all of them
 * static profiler prof(cpus, stacks);
 *
 * void timer_interrupt(const arm64_frame &frame) {                             // on every CPU
 *   prof.sample(this_cpu(), frame, read_that_survives_faults);
 * }
 *
 * prof.start();
 * run_benchmark();
 * prof.stop();
 * structo::debug::write_folded(prof, print, symbol);
 * @endcode
 *
 * `write_folded` prints lines such as `kernel_main;schedule;memcpy 118`, which flamegraph.pl, inferno, speedscope and
 * others draw. Without `symbol`, addresses are printed; `scripts/profile_symbols.py kernel.elf` puts names in their
 * place, those of inlined functions too, or lists the functions that took most time.
 *
 * - Choose a rate that is no divisor or multiple of what else runs on timers: 997 Hz, say, not 1000.
 * - Code that masks interrupts is seen only once it no longer does. Use an interrupt that is not masked for that, if
 *   there is one: an NMI, an FIQ, the overflow of a performance counter.
 * - Compile with `-fno-omit-frame-pointer`, or only the innermost function is seen (see `stack_walk.hpp`); for x86 and
 *   arm64 also with `-mno-omit-leaf-frame-pointer`, or the caller of a function that calls nothing may be missing.
 *
 * A sample takes no lock and allocates nothing. Each CPU has its own part of `stacks`; when that is full, samples of
 * new stacks are only counted (`dropped()`).
 */

#include "stack_walk.hpp"

#include <reloco/array.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/send_sync.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace structo::debug {

/** @brief See the file comment. @tparam Depth The most calls of a stack; the outermost ones are cut off. */
template <typename Arch, std::size_t Depth = 24> class RELOCO_POINTER profiler {
  static_assert(Depth >= 1 && Depth <= 255);

public:
  /** @brief An address. */
  using word = std::conditional_t<detail::crash_layout_of(detail::crash_arch_of<Arch>::value).word == 8, std::uint64_t,
                                  std::uint32_t>;
  using frame_type = typename Arch::frame_type;

  /** @brief A stack and how often it was seen. */
  class stack {
    friend class profiler;
    std::atomic<std::uint32_t> count_{0}; // 0: not used
    std::uint32_t depth_{0};
    reloco::array<word, Depth> calls_{};
  };
  /** @brief What belongs to one CPU. */
  class alignas(64) cpu {
    friend class profiler;
    std::atomic<bool> busy_{false};
    std::atomic<std::uint32_t> samples_{0};
    std::atomic<std::uint32_t> dropped_{0};
    std::uint32_t depth_{0};
    reloco::array<word, Depth> calls_{}; // the sample that is taken now
  };

  constexpr profiler(reloco::span<cpu> cpus RELOCO_LIFETIMEBOUND,
                     reloco::span<stack> stacks RELOCO_LIFETIMEBOUND) noexcept
      : cpus_(cpus), stacks_(stacks), share_(cpus.empty() ? 0 : stacks.size() / cpus.size()) {}

  void start() const noexcept { running_.store(true, std::memory_order_release); }
  /** @brief From here on, no new sample begins. One that another CPU is taking may still be added. */
  void stop() const noexcept { running_.store(false, std::memory_order_release); }

  /**
   * @brief Counts one sample. For the interrupt handler of @p number; one that interrupts another one is dropped.
   * @param read Reads the stack, and returns false for memory that is not there; see `walk_stack`.
   */
  template <typename Read> void sample(std::size_t number, const frame_type &frame, Read &&read) const noexcept {
    if (!running_.load(std::memory_order_acquire) || number >= cpus_.size()) {
      return;
    }
    cpu &c = cpus_[number];
    c.samples_.fetch_add(1, std::memory_order_relaxed);
    if (c.busy_.exchange(true, std::memory_order_acquire)) {
      c.dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    c.depth_ = 0;
    walk_stack<Arch>(
        frame, read,
        [&c](std::uint64_t pc) noexcept {
          if (c.depth_ < Depth) {
            c.calls_[c.depth_] = static_cast<word>(pc);
            ++c.depth_;
          }
        },
        static_cast<unsigned>(Depth));
    if (!add(c, stacks_.nth_chunk(number, share_))) {
      c.dropped_.fetch_add(1, std::memory_order_relaxed);
    }
    c.busy_.store(false, std::memory_order_release);
  }

  /** @brief How often `sample` was called while it ran. */
  [[nodiscard]] std::uint64_t samples() const noexcept {
    std::uint64_t n = 0;
    for (const cpu &c : cpus_) {
      n += c.samples_.load(std::memory_order_relaxed);
    }
    return n;
  }
  /** @brief How many of them are in no stack. */
  [[nodiscard]] std::uint64_t dropped() const noexcept {
    std::uint64_t n = 0;
    for (const cpu &c : cpus_) {
      n += c.dropped_.load(std::memory_order_relaxed);
    }
    return n;
  }

  /** @brief Calls @p f with every stack, `reloco::span<const word>` with the innermost address first, and how often it
   * was seen. It may run while samples are taken. The same stack comes once for each CPU. */
  template <typename F> void each(F &&f) const noexcept {
    for (const stack &s : stacks_) {
      if (const std::uint32_t n = s.count_.load(std::memory_order_acquire); n != 0) {
        f(reloco::span<const word>(s.calls_).first(s.depth_), n);
      }
    }
  }

  /** @brief Forgets everything. Only while it is stopped, and no CPU is in `sample` or `each` any more. */
  void clear() noexcept {
    RELOCO_ASSERT(!running_.load(std::memory_order_relaxed), "profiler: clear() while it runs");
    for (stack &s : stacks_) {
      s.count_.store(0, std::memory_order_relaxed);
    }
    for (cpu &c : cpus_) {
      c.samples_.store(0, std::memory_order_relaxed);
      c.dropped_.store(0, std::memory_order_relaxed);
    }
  }

private:
  /** @brief Only the CPU that owns @p table writes to it. */
  [[nodiscard]] static bool add(const cpu &c, reloco::span<stack> table) noexcept {
    if (table.empty()) {
      return false;
    }
    std::uint32_t hash = 2166136261U;
    for (std::size_t i = 0; i < c.depth_; ++i) {
      hash =
          (hash ^ static_cast<std::uint32_t>(c.calls_[i] ^ static_cast<std::uint64_t>(c.calls_[i]) >> 32U)) * 16777619U;
      hash ^= hash >> 15U;
    }
    const std::size_t tries = table.size() < 32 ? table.size() : 32; // no more: this is an interrupt handler
    std::size_t at = hash % table.size();
    for (std::size_t i = 0; i < tries; ++i) {
      stack &s = table[at];
      const std::uint32_t n = s.count_.load(std::memory_order_relaxed);
      if (n == 0) {
        s.depth_ = c.depth_;
        s.calls_ = c.calls_;
        s.count_.store(1, std::memory_order_release);
        return true;
      }
      if (same(s, c)) {
        s.count_.store(n + 1, std::memory_order_relaxed);
        return true;
      }
      at = at + 1 == table.size() ? 0 : at + 1;
    }
    return false;
  }
  [[nodiscard]] static bool same(const stack &s, const cpu &c) noexcept {
    bool equal = s.depth_ == c.depth_;
    for (std::size_t i = 0; equal && i < c.depth_; ++i) {
      equal = s.calls_[i] == c.calls_[i];
    }
    return equal;
  }

  reloco::span<cpu> cpus_;
  reloco::span<stack> stacks_;
  std::size_t share_;
  mutable std::atomic<bool> running_{false};
};

} // namespace structo::debug

template <typename Arch, std::size_t Depth>
struct RELOCO_UNSAFE("a CPU's part is written by who set its busy flag, and a stack is read once its count is there")
    reloco::is_sync<structo::debug::profiler<Arch, Depth>> : std::true_type {};

namespace structo::debug {

/** @brief Prints an address as `0x...`. */
struct profile_addresses {
  template <typename Print> void operator()(std::uint64_t address, Print &&print) const noexcept {
    reloco::array<char, 18> s{'0', 'x'};
    std::size_t digits = 1;
    while (digits < 16 && address >> (4 * digits) != 0) {
      ++digits;
    }
    for (std::size_t i = 0; i < digits; ++i) {
      s[2 + i] = detail::hex_digits[address >> (4 * (digits - 1 - i)) & 15];
    }
    print(reloco::string_view(reloco::span<const char>(s).first(2 + digits)));
  }
};

/**
 * @brief Prints a line for each stack: its calls, the outermost first and `;` between them, a space, and how often it
 * was seen.
 *
 * @param print `void(reloco::string_view)`.
 * @param symbol `void(std::uint64_t address, Print &&print)`: prints the name of what is at an address, or something
 * else if it knows none. From a `debug_symtab_view`, say.
 */
template <typename Arch, std::size_t Depth, typename Print, typename Symbol = profile_addresses>
void write_folded(const profiler<Arch, Depth> &from, Print &&print, Symbol &&symbol = Symbol{}) noexcept {
  using word = typename profiler<Arch, Depth>::word;
  from.each([&](reloco::span<const word> calls, std::uint32_t count) noexcept {
    for (std::size_t i = calls.size(); i-- != 0;) {
      symbol(std::uint64_t{calls[i]}, print);
      print(i != 0 ? reloco::string_view(";") : reloco::string_view(" "));
    }
    reloco::array<char, 11> s{};
    std::size_t at = s.size();
    s[--at] = '\n';
    do {
      s[--at] = static_cast<char>('0' + count % 10);
      count /= 10;
    } while (count != 0);
    print(reloco::string_view(s.data(), s.size()).substr(at));
  });
}

} // namespace structo::debug
