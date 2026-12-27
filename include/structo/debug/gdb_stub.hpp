// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gdb_stub.hpp
 * @brief `structo::debug::gdb_stub`: GDB on a running kernel, over a serial port or whatever else carries bytes
 * (`gdb_udp_port.hpp` for the network). It is entered from the kernel's exception handler, talks to GDB until that lets
 * the kernel go on, and uses nothing of the kernel but the target below: no memory allocation, no interrupts.
 *
 * GDB can read and write registers and memory, set breakpoints and watchpoints, step, stop the kernel with Ctrl-C, and
 * sees every CPU as a thread. All CPUs stop together; while one steps, the others stand still. (On RISC-V, GDB steps by
 * setting breakpoints and lets the other CPUs run meanwhile, unless told `set scheduler-locking step`.)
 *
 * @code
 * struct target {                                     // all const: every CPU uses it
 *   reloco::optional<std::uint8_t> get() const noexcept;   // a byte from GDB, if there is one: polled
 *   void put(std::uint8_t) const noexcept;                 // a byte to GDB
 *   // False if any of it cannot be accessed: GDB asks for bad addresses, so these must survive a fault. What is
 *   // written may be code: make instruction fetches see it, on every CPU.
 *   bool read_memory(std::uint64_t address, reloco::span<std::uint8_t> out) const noexcept;
 *   bool write_memory(std::uint64_t address, reloco::span<const std::uint8_t> data) const noexcept;
 *   // The rest is optional.
 *   void flush() const noexcept;                           // a packet is complete
 *   void stop_cpus() const noexcept;                       // interrupt all other CPUs: they call park()
 *   void set_stepping(bool) const noexcept;                // debug registers of this CPU: arch/arm64/debug_regs.hpp,
 *   std::size_t hardware_slots(point_kind) const noexcept; // arch/x86/debug_regs.hpp
 *   bool accepts(const hardware_point &) const noexcept;
 *   void load_points(reloco::span<const hardware_point>) const noexcept;
 *   template <typename Print> bool command(reloco::string_view line, Print &&print) const noexcept; // "monitor ..."
 *   void kill() const noexcept;                            // GDB's "kill": restart, say
 *   static constexpr bool reliable = false;                // packets may get lost: both sides confirm them
 * };
 *
 * structo::debug::gdb_stub<structo::debug::gdb_arm64, target, 4> stub(the_target);
 *
 * void on_exception(unsigned cpu, structo::debug::arm64_frame &frame) {
 *   if (const auto why = structo::debug::gdb_arm64::decode(esr(), far()); why && stub.enter(cpu, frame, *why))
 *     return;                                         // restore the frame, which GDB may have changed
 *   panic();
 * }
 * void on_uart_interrupt(unsigned cpu, arm64_frame &frame) {
 *   if (stub.poll())                                  // Ctrl-C, or GDB connects
 *     stub.enter(cpu, frame, {structo::debug::stop_kind::interrupt, structo::debug::gdb_signal::interrupt});
 * }
 * void on_stop_ipi(unsigned cpu, arm64_frame &frame) { stub.park(cpu, frame); }
 * @endcode
 *
 * Every entry comes with interrupts masked. The kernel first stops at a breakpoint compiled into it (`brk`, `ebreak`,
 * `int3`), at a fault, or when GDB connects, and waits there for GDB as long as it takes.
 */

#include "gdb_arch.hpp"

#include <reloco/array.hpp>
#include <reloco/guarded_mutex.hpp>
#include <reloco/hint.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/spin_lock.hpp>
#include <reloco/string_view.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace structo::debug {

namespace detail {

inline constexpr reloco::string_view hex_digits = "0123456789abcdef";

[[nodiscard]] constexpr int hex_digit(std::uint8_t c) noexcept {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

/** @brief The rest of a packet. */
class RELOCO_POINTER gdb_words {
public:
  explicit constexpr gdb_words(reloco::span<const std::uint8_t> text RELOCO_LIFETIMEBOUND) noexcept : text_(text) {}
  [[nodiscard]] constexpr bool empty() const noexcept { return text_.empty(); }
  [[nodiscard]] constexpr reloco::span<const std::uint8_t> rest() const noexcept { return text_; }

  /** @brief Goes past @p word if it comes next. */
  [[nodiscard]] constexpr bool take(reloco::string_view word) noexcept {
    if (text_.size() < word.size())
      return false;
    for (std::size_t i = 0; i < word.size(); ++i)
      if (text_[i] != static_cast<std::uint8_t>(word[i]))
        return false;
    text_ = text_.subspan(word.size());
    return true;
  }
  /** @brief The next character; 0 at the end. */
  constexpr std::uint8_t next() noexcept {
    if (text_.empty())
      return 0;
    const std::uint8_t c = text_[0];
    text_ = text_.subspan(1);
    return c;
  }
  /** @brief A number, which must be there. */
  [[nodiscard]] constexpr reloco::optional<std::uint64_t> number() noexcept {
    std::uint64_t v = 0;
    std::size_t n = 0;
    for (; n < text_.size() && n < 16; ++n) {
      const int d = hex_digit(text_[n]);
      if (d < 0)
        break;
      v = (v << 4) | static_cast<std::uint64_t>(d);
    }
    if (n == 0)
      return reloco::nullopt;
    text_ = text_.subspan(n);
    return v;
  }
  [[nodiscard]] constexpr reloco::optional<std::uint8_t> byte() noexcept {
    if (text_.size() < 2 || hex_digit(text_[0]) < 0 || hex_digit(text_[1]) < 0)
      return reloco::nullopt;
    const int v = hex_digit(text_[0]) * 16 + hex_digit(text_[1]);
    text_ = text_.subspan(2);
    return static_cast<std::uint8_t>(v);
  }
  /** @brief A thread: -1 for all, 0 for any. */
  [[nodiscard]] constexpr reloco::optional<std::int64_t> thread() noexcept {
    if (take("-1"))
      return std::int64_t{-1};
    const auto n = number();
    return n && *n < 0x7FFF'FFFF ? reloco::optional<std::int64_t>(static_cast<std::int64_t>(*n)) : reloco::nullopt;
  }

private:
  reloco::span<const std::uint8_t> text_;
};

/** @brief Takes packets, `$data#checksum`, out of a stream of bytes. */
template <std::size_t Size> class gdb_reader {
public:
  enum class event : std::uint8_t { none, packet, damaged, interrupt, resend, accepted };

  [[nodiscard]] event feed(std::uint8_t c) noexcept {
    switch (state_) {
    case state::outside:
      if (c == '$')
        start();
      return c == 0x03 ? event::interrupt : c == '-' ? event::resend : c == '+' ? event::accepted : event::none;
    case state::data:
      if (c == '$') { // the end of the last one was lost
        start();
      } else if (c == '#') {
        state_ = state::sum_high;
      } else {
        sum_ = static_cast<std::uint8_t>(sum_ + c);
        if (size_ < data_.size())
          data_[size_] = c;
        ++size_;
      }
      return event::none;
    case state::sum_high:
      high_ = c;
      state_ = state::sum_low;
      return event::none;
    case state::sum_low:
      state_ = state::outside;
      return hex_digit(high_) >= 0 && hex_digit(high_) * 16 + hex_digit(c) == sum_ ? event::packet : event::damaged;
    }
    return event::none;
  }
  /** @brief The last packet's data; nothing of one that is too long. */
  [[nodiscard]] reloco::span<const std::uint8_t> data() const noexcept RELOCO_LIFETIMEBOUND {
    return data_.as_span().first(size_ <= data_.size() ? size_ : 0);
  }

private:
  enum class state : std::uint8_t { outside, data, sum_high, sum_low };
  void start() noexcept {
    state_ = state::data;
    size_ = 0;
    sum_ = 0;
  }
  reloco::array<std::uint8_t, Size> data_{};
  std::size_t size_ = 0;
  state state_ = state::outside;
  std::uint8_t sum_ = 0;
  std::uint8_t high_ = 0;
};

/** @brief The data of a packet to send. What does not fit is left out. */
template <std::size_t Size> class gdb_writer {
public:
  void clear() noexcept { size_ = 0; }
  void put(std::uint8_t c) noexcept {
    if (size_ < data_.size())
      data_[size_++] = c;
  }
  void text(reloco::string_view s) noexcept {
    for (const char c : s)
      put(static_cast<std::uint8_t>(c));
  }
  void byte(std::uint8_t v) noexcept {
    put(static_cast<std::uint8_t>(hex_digits[v >> 4]));
    put(static_cast<std::uint8_t>(hex_digits[v & 15]));
  }
  void number(std::uint64_t v) noexcept {
    bool started = false; // by halves: a 32-bit CPU may have no 64-bit shift
    for (const std::uint32_t half : {static_cast<std::uint32_t>(v >> 32), static_cast<std::uint32_t>(v)})
      for (int shift = 28; shift >= 0; shift -= 4) {
        const std::uint32_t digit = (half >> shift) & 15;
        started = started || digit != 0;
        if (started)
          put(static_cast<std::uint8_t>(hex_digits[digit]));
      }
    if (!started)
      put('0');
  }
  /** @brief A register's value: its bytes in memory order. */
  void value(std::uint64_t v, std::size_t size) noexcept {
    for (; size != 0; --size, v >>= 8)
      byte(static_cast<std::uint8_t>(v));
  }
  [[nodiscard]] std::size_t room() const noexcept { return data_.size() - size_; }
  [[nodiscard]] reloco::span<const std::uint8_t> data() const noexcept RELOCO_LIFETIMEBOUND {
    return data_.as_span().first(size_);
  }

private:
  reloco::array<std::uint8_t, Size> data_{};
  std::size_t size_ = 0;
};

template <typename T, typename = void> struct gdb_reliable : std::true_type {};
template <typename T> struct gdb_reliable<T, std::void_t<decltype(T::reliable)>> : std::bool_constant<T::reliable> {};
template <typename T, typename = void> struct gdb_can_flush : std::false_type {};
template <typename T>
struct gdb_can_flush<T, std::void_t<decltype(std::declval<const T &>().flush())>> : std::true_type {};
template <typename T, typename = void> struct gdb_can_stop : std::false_type {};
template <typename T>
struct gdb_can_stop<T, std::void_t<decltype(std::declval<const T &>().stop_cpus())>> : std::true_type {};
template <typename T, typename = void> struct gdb_can_step : std::false_type {};
template <typename T>
struct gdb_can_step<T, std::void_t<decltype(std::declval<const T &>().set_stepping(true))>> : std::true_type {};
template <typename T, typename = void> struct gdb_has_points : std::false_type {};
template <typename T>
struct gdb_has_points<T, std::void_t<decltype(std::declval<const T &>().hardware_slots(point_kind::write))>>
    : std::true_type {};
template <typename T, typename = void> struct gdb_can_kill : std::false_type {};
template <typename T>
struct gdb_can_kill<T, std::void_t<decltype(std::declval<const T &>().kill())>> : std::true_type {};
struct gdb_no_print {
  void operator()(reloco::string_view) const noexcept {}
};
template <typename T, typename = void> struct gdb_has_commands : std::false_type {};
template <typename T>
struct gdb_has_commands<T,
                        std::void_t<decltype(std::declval<const T &>().command(reloco::string_view(), gdb_no_print{}))>>
    : std::true_type {};

} // namespace detail

/** @brief The least `Packet` of a `gdb_stub` for @p Arch: all registers in one packet. */
template <typename Arch> inline constexpr std::size_t gdb_min_packet = Arch::registers * 16 + 64;

/**
 * @brief The stub, shared by all CPUs. See the file's description.
 * @tparam Arch         `gdb_arm64`, `gdb_riscv<Word>`, `gdb_x86_64`, `gdb_i386`.
 * @tparam Cpus         CPUs are numbered from 0 to below this; GDB shows CPU n as thread n + 1.
 * @tparam Breakpoints  Breakpoint instructions at a time. (Those in debug registers are up to the target.)
 * @tparam Packet       The longest packet; there are two buffers of this size in the object.
 */
template <typename Arch, typename Target, std::size_t Cpus = 1, std::size_t Breakpoints = 32, std::size_t Packet = 1024,
          typename Lock = reloco::spin_lock>
class RELOCO_POINTER gdb_stub {
  static_assert(Packet >= gdb_min_packet<Arch>, "the registers do not fit into a packet");

public:
  using frame_type = typename Arch::frame_type;

  explicit gdb_stub(const Target &target RELOCO_LIFETIMEBOUND) noexcept : target_(target) {}
  gdb_stub(const gdb_stub &) = delete;
  gdb_stub &operator=(const gdb_stub &) = delete;

  /**
   * @brief CPU @p cpu has stopped, with its registers in @p frame. Returns when it may go on with what is then in the
   * frame. False, at once, if this CPU already was in here: the stub or the target's own code failed.
   */
  [[nodiscard]] bool enter(unsigned cpu, frame_type &frame, const stop_reason &why) const noexcept {
    if (cpu >= Cpus || cpus_[cpu].frame.load() != nullptr)
      return false;
    quiet(cpu);
    const slot &me = cpus_[cpu];
    std::uint32_t epoch = epoch_.load();
    me.stopped.store(true);
    publish(me, frame);
    bool parked = false;
    for (;;) {
      if (parked) {
        if (epoch_.load() != epoch || alone_.load() == static_cast<int>(cpu))
          break;
      } else if (const int s = alone_.load(); s < 0 || s == static_cast<int>(cpu)) {
        if (const auto held = session_.try_lock()) {
          epoch = epoch_.load();
          const next_step what = run(**held, cpu, frame, why);
          me.stopped.store(false);
          if (what == next_step::all || alone_.load() == static_cast<int>(cpu))
            break;
          parked = true; // another CPU runs alone
          continue;
        }
      }
      reloco::hint::spin_loop();
    }
    leave(cpu);
    return true;
  }

  /** @brief Called on a CPU that `Target::stop_cpus` interrupted: holds it, with its registers for GDB to see, until
   * the kernel goes on. */
  void park(unsigned cpu, frame_type &frame) const noexcept {
    if (cpu >= Cpus || cpus_[cpu].frame.load() != nullptr)
      return;
    const std::uint32_t epoch = epoch_.load();
    if (!open_.load())
      return; // too late
    quiet(cpu);
    publish(cpus_[cpu], frame);
    while (epoch_.load() == epoch && alone_.load() != static_cast<int>(cpu))
      reloco::hint::spin_loop();
    leave(cpu);
  }

  /** @brief Takes what has come from GDB while the kernel runs: call it when bytes arrive, or now and then. True if GDB
   * wants the kernel to stop: call `enter`. */
  [[nodiscard]] bool poll() const noexcept {
    const auto held = session_.try_lock();
    if (!held)
      return false;
    session &g = **held;
    while (const auto c = target_.get())
      if (wants_stop(g, *c))
        return true;
    return g.waiting;
  }

  /** @brief `poll` for one byte that the kernel has taken from the port itself. */
  [[nodiscard]] bool feed(std::uint8_t c) const noexcept {
    const auto held = session_.try_lock();
    return held && wants_stop(**held, c);
  }

  /** @brief Shows @p text in GDB, if one is there and the kernel runs. Interrupts must be masked. */
  void console(reloco::string_view text) const noexcept {
    const auto held = session_.try_lock();
    if (held && (**held).attached)
      print((**held).out, text);
  }

  /** @brief GDB has connected, and not detached since. */
  [[nodiscard]] bool attached() const noexcept { return attached_.load(); }

private:
  enum class next_step : std::uint8_t { all, one };

  struct slot {
    mutable std::atomic<frame_type *> frame{nullptr}; ///< While this CPU is held.
    mutable std::atomic<bool> stopped{false};         ///< It has a reason of its own that GDB was not told.
  };
  struct patch {
    std::uint64_t address = 0;
    reloco::array<std::uint8_t, 4> saved{};
    std::uint8_t size = 0; ///< 0: not used.
  };
  using writer = detail::gdb_writer<Packet>;
  struct patches {
    reloco::array<patch, Breakpoints> breakpoints{};
    reloco::array<patch, 4> step_traps{};
  };
  struct session {
    detail::gdb_reader<Packet> in{};
    writer out{};
    patches code{};
    std::uint64_t step_state = 0;
    unsigned alone_cpu = 0;
    unsigned selected = 0; ///< The CPU whose registers GDB asks for.
    bool attached = false;
    bool waiting = false;  ///< `in` has a packet that was not looked at.
    bool told = true;      ///< GDB knows that the kernel stands still.
    bool held = false;     ///< The other CPUs have been stopped.
    bool alone = false;    ///< Only `alone_cpu` runs,
    bool stepping = false; ///< for one instruction.
    bool no_ack = false;
    bool accepted = false; ///< A `+` came since the last packet, but for
    bool last_ack = false; ///< the last one that is due before they end.
    bool swbreak = false;
    bool hwbreak = false;
  };
  /** A hardware point, which every CPU reads as it goes on. A 32-bit CPU may have no 64-bit atomics. */
  struct shared_point {
    mutable std::atomic<std::uint32_t> low{0};
    mutable std::atomic<std::uint32_t> high{0};
    mutable std::atomic<std::uint32_t> what{0}; ///< 0: not used.
    [[nodiscard]] std::uint64_t address() const noexcept { return (std::uint64_t{high.load()} << 32) | low.load(); }
  };
  static constexpr std::size_t max_points = 32;

  // ---- CPUs ----

  static void publish(const slot &me, frame_type &frame) noexcept {
    RELOCO_UNSAFE("the CPU stays in enter() or park(), which leave() ends by taking the pointer back") {
      me.frame.store(reloco::unsafe_unbound(&frame));
    }
  }
  /** Debug registers off, so that the stub does not trip over them. */
  void quiet(unsigned cpu) const noexcept {
    if constexpr (detail::gdb_has_points<Target>::value)
      target_.load_points({});
    if constexpr (detail::gdb_can_step<Target>::value)
      if (trace_.load() && alone_.load() == static_cast<int>(cpu))
        target_.set_stepping(false);
  }
  void leave(unsigned cpu) const noexcept {
    if constexpr (detail::gdb_has_points<Target>::value) {
      reloco::array<hardware_point, max_points> all{};
      std::size_t n = 0;
      for (const shared_point &p : points_)
        if (const std::uint32_t what = p.what.load(); what != 0)
          all[n++] = {static_cast<point_kind>(what & 0xFF), static_cast<std::uint8_t>(what >> 8), p.address()};
      target_.load_points(all.as_span().first(n));
    }
    if constexpr (detail::gdb_can_step<Target>::value)
      if (trace_.load() && alone_.load() == static_cast<int>(cpu))
        target_.set_stepping(true);
    cpus_[cpu].frame.store(nullptr);
  }
  /** The registers of @p cpu, if it is held. */
  [[nodiscard]] reloco::optional<frame_type &> frame_of(unsigned cpu) const noexcept {
    if (cpu >= Cpus)
      return reloco::nullopt;
    RELOCO_UNSAFE("a CPU with a frame spins in enter() or park() until the session, which the caller holds, lets it "
                  "go; only the session's holder uses the frame") {
      frame_type *const f = cpus_[cpu].frame.load();
      return f != nullptr ? reloco::optional<frame_type &>(*f) : reloco::nullopt;
    }
  }
  void hold_others(session &g, unsigned cpu) const noexcept {
    if (g.held)
      return;
    open_.store(true);
    g.held = true;
    if constexpr (detail::gdb_can_stop<Target>::value) {
      target_.stop_cpus();
      // One that does not answer (masked interrupts, or never started) is left out.
      for (std::uint32_t spins = 0; spins < (1u << 22); ++spins) {
        std::size_t n = 0;
        for (std::size_t i = 0; i < Cpus; ++i)
          n += i == cpu || cpus_[i].frame.load() != nullptr ? 1 : 0;
        if (n == Cpus)
          break;
        reloco::hint::spin_loop();
      }
    }
  }
  void release_others(session &g, unsigned cpu) const noexcept {
    g.held = false;
    open_.store(false);
    epoch_.fetch_add(1);
    // The next session must not take one that is about to go for one that is held.
    for (std::size_t i = 0; i < Cpus; ++i)
      while (i != cpu && cpus_[i].frame.load() != nullptr && !cpus_[i].stopped.load())
        reloco::hint::spin_loop();
  }

  // ---- a stop ----

  [[nodiscard]] next_step run(session &g, unsigned cpu, frame_type &frame, stop_reason why) const noexcept {
    hold_others(g, cpu);
    const bool stepped = g.stepping && g.alone_cpu == cpu;
    const bool real = settle(g, frame, why, stepped);
    if (g.alone)
      end_alone(g);
    if (!real) { // somebody else's breakpoint, removed since: the instruction runs now
      release_others(g, cpu);
      return next_step::all;
    }
    g.selected = cpu;
    if (g.attached && !g.told) {
      g.out.clear();
      say_stop(g, cpu, why);
      transmit(g.out);
    }
    g.told = true;
    for (;;) {
      if (!g.waiting) {
        const auto c = target_.get();
        if (!c) {
          reloco::hint::spin_loop();
          continue;
        }
        using event = typename detail::gdb_reader<Packet>::event;
        const event e = g.in.feed(*c);
        if (e == event::accepted)
          g.accepted = !g.last_ack;
        g.last_ack = g.last_ack && e != event::accepted;
        if (e == event::resend && !g.no_ack)
          transmit(g.out);
        if (e == event::damaged && !g.no_ack)
          acknowledge('-');
        if (e != event::packet)
          continue;
      }
      g.waiting = false;
      if (g.accepted && detail::gdb_words(g.in.data()).take("qSupported"))
        g.no_ack = false; // a debugger that has just connected: the last one may have gone without a word
      g.accepted = false;
      g.attached = true;
      attached_.store(true);
      if (!g.no_ack)
        acknowledge('+');
      g.out.clear();
      switch (handle(g, cpu, why)) {
      case result::reply:
        transmit(g.out);
        break;
      case result::one:
        g.told = false;
        return next_step::one;
      case result::all:
        g.told = false;
        release_others(g, cpu);
        return next_step::all;
      }
    }
  }

  /** Sets pc right after a breakpoint; false if there is none (any more) where the CPU found one. */
  [[nodiscard]] bool settle(session &g, frame_type &frame, stop_reason &why, bool stepped) const noexcept {
    if (why.kind != stop_kind::breakpoint)
      return true;
    const std::uint64_t at = Arch::get(frame, Arch::pc_register) - Arch::trap_advance;
    const auto here = [at](const patch &p) noexcept { return p.size != 0 && p.address == at; };
    for (const patch &p : g.code.step_traps)
      if (here(p) && stepped) {
        Arch::set(frame, Arch::pc_register, at);
        why.kind = stop_kind::step;
        return true;
      }
    for (const patch &p : g.code.breakpoints)
      if (here(p)) {
        Arch::set(frame, Arch::pc_register, at);
        return true;
      }
    reloco::array<std::uint8_t, 4> code{};
    std::size_t have = 0;
    for (std::size_t n = Arch::trap.size(); n != 0 && have == 0; n /= 2)
      have = target_.read_memory(at, code.as_span().first(n)) ? n : 0;
    const std::size_t length = Arch::is_trap(code.as_span().first(have));
    Arch::set(frame, Arch::pc_register, at + length); // compiled in: go on behind it
    why.kind = stop_kind::fault;                      // for GDB, which did not set it
    return length != 0;
  }

  /** Lets @p cpu run one instruction, while the others are held. */
  [[nodiscard]] bool begin_step(session &g, unsigned cpu) const noexcept {
    const auto frame = frame_of(cpu);
    if (!frame)
      return false;
    if constexpr (Arch::software_step) {
      const step_targets to = Arch::next(*frame, [this, &g](std::uint64_t at, reloco::span<std::uint8_t> out) noexcept {
        return read(g.code, at, out);
      });
      if (to.count == 0)
        return false;
      for (std::size_t i = 0; i < to.count; ++i) {
        // Next to a compressed instruction, a full breakpoint could reach into the one behind it.
        reloco::array<std::uint8_t, 1> first{};
        const bool full = read(g.code, to.at[i], first.as_span()) && (first[0] & 3) == 3;
        if (!place(g.code.step_traps[i], to.at[i], full ? 4 : 2)) {
          remove_step_traps(g);
          return false;
        }
      }
    } else {
      g.step_state = Arch::begin_step(*frame);
    }
    g.stepping = true;
    trace_.store(true);
    go_alone(g, cpu);
    return true;
  }
  /** Lets @p cpu run, while the others are held. */
  void go_alone(session &g, unsigned cpu) const noexcept {
    g.alone = true;
    g.alone_cpu = cpu;
    alone_.store(static_cast<int>(cpu));
  }
  void end_alone(session &g) const noexcept {
    if (g.stepping) {
      if constexpr (Arch::software_step) {
        remove_step_traps(g);
      } else if (const auto frame = frame_of(g.alone_cpu)) {
        Arch::end_step(*frame, g.step_state);
      }
    }
    g.alone = false;
    g.stepping = false;
    trace_.store(false);
    alone_.store(-1);
  }
  void remove_step_traps(session &g) const noexcept {
    for (patch &p : g.code.step_traps)
      (void)unplace(p);
  }

  // ---- memory ----

  [[nodiscard]] bool place(patch &p, std::uint64_t at, std::size_t kind) const noexcept {
    const std::size_t n = Arch::trap_size(kind);
    if (!target_.read_memory(at, p.saved.as_span().first(n)))
      return false;
    bool written = false;
    if constexpr (Arch::software_step) {
      if (n == 2)
        written = target_.write_memory(at, reloco::span<const std::uint8_t>(Arch::compressed_trap.as_span()));
    }
    if (n == Arch::trap.size())
      written = target_.write_memory(at, reloco::span<const std::uint8_t>(Arch::trap.as_span()));
    if (!written)
      return false;
    p.address = at;
    p.size = static_cast<std::uint8_t>(n);
    return true;
  }
  [[nodiscard]] bool unplace(patch &p) const noexcept {
    if (p.size == 0)
      return true;
    const bool ok = target_.write_memory(p.address, reloco::span<const std::uint8_t>(p.saved.as_span().first(p.size)));
    p.size = 0;
    return ok;
  }
  /** Calls @p f with the offset in a piece of memory at @p at, and the saved byte, of every byte that a breakpoint
   * covers. */
  template <typename F> static void covered(patches &code, std::uint64_t at, std::size_t size, F &&f) noexcept {
    const auto one = [&](patch &p) noexcept {
      for (std::size_t i = 0; i < p.size; ++i)
        if (p.address + i - at < size)
          f(static_cast<std::size_t>(p.address + i - at), p.saved[i]);
    };
    for (patch &p : code.breakpoints)
      one(p);
    for (patch &p : code.step_traps)
      one(p);
  }
  /** Memory as it is without breakpoints. */
  [[nodiscard]] bool read(patches &code, std::uint64_t at, reloco::span<std::uint8_t> out) const noexcept {
    if (!target_.read_memory(at, out))
      return false;
    covered(code, at, out.size(), [out](std::size_t i, std::uint8_t &saved) noexcept { out[i] = saved; });
    return true;
  }
  /** Writes under the breakpoints, which stay. */
  [[nodiscard]] bool write(patches &code, std::uint64_t at, reloco::span<std::uint8_t> data) const noexcept {
    reloco::array<std::uint8_t, chunk> there{};
    const auto now = there.as_span().first(data.size());
    bool any = false;
    covered(code, at, data.size(), [&any](std::size_t, std::uint8_t &) noexcept { any = true; });
    if (any) {
      if (!target_.read_memory(at, now))
        return false;
      covered(code, at, data.size(), [data, now](std::size_t i, std::uint8_t &saved) noexcept {
        saved = data[i];
        data[i] = now[i];
      });
    }
    return target_.write_memory(at, reloco::span<const std::uint8_t>(data));
  }

  // ---- the port ----

  void acknowledge(char c) const noexcept {
    target_.put(static_cast<std::uint8_t>(c));
    flush();
  }
  void flush() const noexcept {
    if constexpr (detail::gdb_can_flush<Target>::value)
      target_.flush();
  }
  void transmit(const writer &out) const noexcept {
    std::uint8_t sum = 0;
    target_.put('$');
    for (const std::uint8_t c : out.data()) {
      target_.put(c);
      sum = static_cast<std::uint8_t>(sum + c);
    }
    target_.put('#');
    target_.put(static_cast<std::uint8_t>(detail::hex_digits[sum >> 4]));
    target_.put(static_cast<std::uint8_t>(detail::hex_digits[sum & 15]));
    flush();
  }
  /** Text for GDB's console. */
  void print(writer &out, reloco::string_view text) const noexcept {
    while (!text.empty()) {
      const std::size_t n = text.size() < chunk ? text.size() : chunk;
      out.clear();
      out.put('O');
      for (std::size_t i = 0; i < n; ++i)
        out.byte(static_cast<std::uint8_t>(text[i]));
      transmit(out);
      text = text.substr(n);
    }
  }
  [[nodiscard]] static bool wants_stop(session &g, std::uint8_t c) noexcept {
    using event = typename detail::gdb_reader<Packet>::event;
    const event e = g.in.feed(c);
    if (e == event::packet)
      g.waiting = true;
    return e == event::packet || e == event::interrupt;
  }

  // ---- commands ----

  enum class result : std::uint8_t { reply, one, all };
  static constexpr std::size_t chunk = 64;

  static void refuse(writer &out, reloco::string_view code = "E01") noexcept { out.text(code); }

  /** Handles the packet in `g.in`; the answer is in `g.out`: nothing for what is not known, as the protocol wants. */
  [[nodiscard]] result handle(session &g, unsigned cpu, const stop_reason &why) const noexcept {
    detail::gdb_words in(g.in.data());
    switch (in.next()) {
    case '?':
      say_stop(g, cpu, why);
      return result::reply;
    case 'g':
      for (unsigned n = 0; n < Arch::registers; ++n)
        say_register(g, n);
      return result::reply;
    case 'G':
      set_registers(g);
      return result::reply;
    case 'p':
      if (const auto n = in.number(); n && *n < Arch::registers)
        say_register(g, static_cast<unsigned>(*n));
      else
        refuse(g.out);
      return result::reply;
    case 'P':
      set_register(g);
      return result::reply;
    case 'm':
      read_command(g);
      return result::reply;
    case 'M':
      write_command(g, false);
      return result::reply;
    case 'X':
      write_command(g, true);
      return result::reply;
    case 'Z':
      point_command(g, true);
      return result::reply;
    case 'z':
      point_command(g, false);
      return result::reply;
    case 'H':
      if (in.next() == 'g')
        if (const auto t = in.thread(); t && *t > 0) {
          if (!frame_of(static_cast<unsigned>(*t - 1))) {
            refuse(g.out);
            return result::reply;
          }
          g.selected = static_cast<unsigned>(*t - 1);
        }
      g.out.text("OK");
      return result::reply;
    case 'T':
      if (const auto t = in.thread(); t && *t > 0 && frame_of(static_cast<unsigned>(*t - 1)))
        g.out.text("OK");
      else
        refuse(g.out);
      return result::reply;
    case 'c':
      return go_to(g, cpu) ? result::all : result::reply;
    case 'C':
      return result::all;
    case 's':
      if (!go_to(g, cpu))
        return result::reply;
      return step(g, cpu);
    case 'S':
      return step(g, cpu);
    case 'v':
      return v_command(g, cpu);
    case 'q':
    case 'Q':
      query(g, cpu);
      return result::reply;
    case 'D':
      acknowledged(g);
      detach(g);
      return result::all;
    case 'k':
      return kill(g);
    default:
      return result::reply;
    }
  }

  void acknowledged(session &g) const noexcept {
    g.out.clear();
    g.out.text("OK");
    transmit(g.out);
  }
  void detach(session &g) const noexcept {
    for (patch &p : g.code.breakpoints)
      (void)unplace(p);
    for (const shared_point &p : points_)
      p.what.store(0);
    g.attached = false;
    g.no_ack = false;
    attached_.store(false);
  }
  [[nodiscard]] result kill(session &g) const noexcept {
    detach(g);
    if constexpr (detail::gdb_can_kill<Target>::value)
      target_.kill();
    return result::all;
  }
  [[nodiscard]] result step(session &g, unsigned cpu) const noexcept {
    if (begin_step(g, cpu))
      return result::one;
    g.out.clear();
    refuse(g.out);
    return result::reply;
  }
  /** The address that `c` and `s` may have. */
  [[nodiscard]] bool go_to(session &g, unsigned cpu) const noexcept {
    detail::gdb_words in(g.in.data().subspan(1));
    if (in.empty())
      return true;
    const auto at = in.number();
    const auto frame = frame_of(cpu);
    if (!at || !frame) {
      refuse(g.out);
      return false;
    }
    Arch::set(*frame, Arch::pc_register, *at);
    return true;
  }
  [[nodiscard]] result v_command(session &g, unsigned cpu) const noexcept {
    detail::gdb_words in(g.in.data());
    if (in.take("vCont?")) {
      g.out.text("vCont;c;C;s;S");
      return result::reply;
    }
    if (in.take("vKill")) {
      acknowledged(g);
      return kill(g);
    }
    if (!in.take("vCont"))
      return result::reply;
    // One CPU steps, or all go on, or one does: an action that steps decides.
    std::int64_t only = 0;
    while (in.next() == ';') {
      const std::uint8_t action = in.next();
      if (action == 'C' || action == 'S')
        (void)in.byte();
      std::int64_t thread = -1;
      if (in.take(":"))
        thread = in.thread().value_or(-1);
      if (action == 's' || action == 'S')
        return step(g, thread > 0 ? static_cast<unsigned>(thread - 1) : cpu);
      only = only == 0 ? thread : -1;
    }
    if (only <= 0 || Cpus == 1)
      return result::all;
    if (!frame_of(static_cast<unsigned>(only - 1))) {
      refuse(g.out);
      return result::reply;
    }
    go_alone(g, static_cast<unsigned>(only - 1));
    return result::one;
  }

  void say_stop(session &g, unsigned cpu, const stop_reason &why) const noexcept {
    g.out.put('T');
    g.out.byte(why.signal);
    g.out.text("thread:");
    g.out.number(cpu + 1);
    g.out.put(';');
    if (why.kind == stop_kind::watchpoint) {
      const hardware_point p = watched(why.address);
      g.out.text(p.kind == point_kind::read ? "rwatch:" : p.kind == point_kind::access ? "awatch:" : "watch:");
      g.out.number(p.address);
      g.out.put(';');
    } else if (why.kind == stop_kind::breakpoint && g.swbreak) {
      g.out.text("swbreak:;");
    } else if (why.kind == stop_kind::hardware_breakpoint && g.hwbreak) {
      g.out.text("hwbreak:;");
    }
    if (const auto frame = frame_of(cpu))
      for (const unsigned n : {Arch::sp_register, Arch::pc_register}) { // GDB always wants these
        g.out.byte(static_cast<std::uint8_t>(n));
        g.out.put(':');
        g.out.value(Arch::get(*frame, n), Arch::register_size(n));
        g.out.put(';');
      }
  }
  /** The watchpoint that an access to @p address has hit: the nearest, as a CPU may report the start of a wider
   * access. */
  [[nodiscard]] hardware_point watched(std::uint64_t address) const noexcept {
    hardware_point best{point_kind::write, 0, address};
    std::uint64_t distance = 64;
    for (const shared_point &p : points_) {
      const std::uint32_t what = p.what.load();
      const auto kind = static_cast<point_kind>(what & 0xFF);
      if (what == 0 || kind == point_kind::execute)
        continue;
      const std::uint64_t at = p.address();
      const std::uint64_t end = at + (what >> 8);
      const std::uint64_t d = address < at ? at - address : address < end ? 0 : address - end + 1;
      if (d < distance) {
        distance = d;
        best = {kind, static_cast<std::uint8_t>(what >> 8), at};
      }
    }
    return best;
  }

  void say_register(session &g, unsigned n) const noexcept {
    if (const auto frame = frame_of(g.selected))
      g.out.value(Arch::get(*frame, n), Arch::register_size(n));
    else
      for (std::size_t i = 0; i < 2 * Arch::register_size(n); ++i)
        g.out.put('x');
  }
  [[nodiscard]] static reloco::optional<std::uint64_t> value(detail::gdb_words &in, std::size_t size) noexcept {
    reloco::array<std::uint32_t, 2> half{};
    for (std::size_t i = 0; i < size; ++i) {
      const auto b = in.byte();
      if (!b)
        return reloco::nullopt;
      half[i / 4] |= std::uint32_t{*b} << (8 * (i % 4));
    }
    return (std::uint64_t{half[1]} << 32) | half[0];
  }
  void set_registers(session &g) const noexcept {
    detail::gdb_words in(g.in.data().subspan(1));
    const auto frame = frame_of(g.selected);
    if (!frame)
      return refuse(g.out);
    for (unsigned n = 0; n < Arch::registers; ++n) {
      const auto v = value(in, Arch::register_size(n));
      if (!v)
        return refuse(g.out);
      Arch::set(*frame, n, *v);
    }
    g.out.text("OK");
  }
  void set_register(session &g) const noexcept {
    detail::gdb_words in(g.in.data().subspan(1));
    const auto n = in.number();
    const auto frame = frame_of(g.selected);
    if (!n || *n >= Arch::registers || !in.take("=") || !frame)
      return refuse(g.out);
    const auto v = value(in, Arch::register_size(static_cast<unsigned>(*n)));
    if (!v)
      return refuse(g.out);
    Arch::set(*frame, static_cast<unsigned>(*n), *v);
    g.out.text("OK");
  }

  void read_command(session &g) const noexcept {
    detail::gdb_words in(g.in.data().subspan(1));
    const auto at = in.number();
    const bool comma = in.take(",");
    const auto length = in.number();
    if (!at || !comma || !length)
      return refuse(g.out);
    std::uint64_t done = 0;
    reloco::array<std::uint8_t, chunk> piece{};
    std::size_t step = chunk;
    while (done < *length && g.out.room() >= 2) {
      std::size_t n = *length - done < step ? static_cast<std::size_t>(*length - done) : step;
      n = g.out.room() / 2 < n ? g.out.room() / 2 : n;
      if (!read(g.code, *at + done, piece.as_span().first(n))) {
        if (n == 1)
          break; // GDB may get less than it asked for
        step = n / 2;
        continue;
      }
      for (std::size_t i = 0; i < n; ++i)
        g.out.byte(piece[i]);
      done += n;
    }
    if (done == 0 && *length != 0)
      refuse(g.out, "E0e");
  }
  void write_command(session &g, bool binary) const noexcept {
    detail::gdb_words in(g.in.data().subspan(1));
    const auto at = in.number();
    const bool comma = in.take(",");
    const auto length = in.number();
    if (!at || !comma || !length || !in.take(":"))
      return refuse(g.out);
    reloco::array<std::uint8_t, chunk> piece{};
    for (std::uint64_t done = 0; done < *length;) {
      const std::size_t n = *length - done < chunk ? static_cast<std::size_t>(*length - done) : chunk;
      for (std::size_t i = 0; i < n; ++i) {
        if (in.empty())
          return refuse(g.out);
        if (binary) {
          const std::uint8_t c = in.next();
          piece[i] = c == '}' ? static_cast<std::uint8_t>(in.next() ^ 0x20) : c;
        } else if (const auto b = in.byte()) {
          piece[i] = *b;
        } else {
          return refuse(g.out);
        }
      }
      if (!write(g.code, *at + done, piece.as_span().first(n)))
        return refuse(g.out, "E0e");
      done += n;
    }
    g.out.text("OK");
  }

  void point_command(session &g, bool set) const noexcept {
    detail::gdb_words in(g.in.data().subspan(1));
    const std::uint8_t type = in.next();
    const bool comma = in.take(",");
    const auto at = in.number();
    const bool comma2 = in.take(",");
    const auto kind = in.number();
    if (!comma || !at || !comma2 || !kind || type < '0' || type > '4')
      return refuse(g.out);
    if (type == '0') {
      if (set ? add_breakpoint(g, *at, static_cast<std::size_t>(*kind)) : remove_breakpoint(g, *at))
        g.out.text("OK");
      else
        refuse(g.out, "E0e");
      return;
    }
    if constexpr (detail::gdb_has_points<Target>::value) {
      const hardware_point p{static_cast<point_kind>(type - '0'), static_cast<std::uint8_t>(*kind), *at};
      if (*kind == 0 || *kind > 0xFF || !(set ? add_point(p) : remove_point(p)))
        return refuse(g.out, "E0e");
      g.out.text("OK");
    }
  }
  [[nodiscard]] bool add_breakpoint(session &g, std::uint64_t at, std::size_t kind) const noexcept {
    std::size_t free = Breakpoints;
    for (std::size_t i = 0; i < Breakpoints; ++i) {
      if (g.code.breakpoints[i].size == 0)
        free = i;
      else if (g.code.breakpoints[i].address == at)
        return true;
    }
    return free != Breakpoints && place(g.code.breakpoints[free], at, kind);
  }
  [[nodiscard]] bool remove_breakpoint(session &g, std::uint64_t at) const noexcept {
    for (patch &p : g.code.breakpoints)
      if (p.size != 0 && p.address == at)
        return unplace(p);
    return true;
  }
  [[nodiscard]] static std::uint32_t packed(const hardware_point &p) noexcept {
    return static_cast<std::uint32_t>(p.kind) | (std::uint32_t{p.size} << 8);
  }
  [[nodiscard]] bool add_point(const hardware_point &p) const noexcept {
    if (!target_.accepts(p))
      return false;
    const bool code = p.kind == point_kind::execute;
    std::size_t same = 0;
    std::size_t free = max_points;
    for (std::size_t i = 0; i < max_points; ++i) {
      const std::uint32_t what = points_[i].what.load();
      if (what == 0)
        free = i;
      else if (what == packed(p) && points_[i].address() == p.address)
        return true;
      else
        same += (static_cast<point_kind>(what & 0xFF) == point_kind::execute) == code ? 1 : 0;
    }
    if (free == max_points || same >= target_.hardware_slots(p.kind))
      return false;
    points_[free].low.store(static_cast<std::uint32_t>(p.address));
    points_[free].high.store(static_cast<std::uint32_t>(p.address >> 32));
    points_[free].what.store(packed(p));
    return true;
  }
  [[nodiscard]] bool remove_point(const hardware_point &p) const noexcept {
    for (const shared_point &q : points_)
      if (q.what.load() == packed(p) && q.address() == p.address)
        q.what.store(0);
    return true;
  }

  void query(session &g, unsigned cpu) const noexcept {
    detail::gdb_words in(g.in.data());
    if (in.take("qSupported")) {
      g.swbreak = mentions(in.rest(), "swbreak+");
      g.hwbreak = mentions(in.rest(), "hwbreak+");
      g.out.text("PacketSize=");
      g.out.number(Packet);
      g.out.text(";qXfer:features:read+;swbreak+;hwbreak+;vContSupported+");
      if constexpr (detail::gdb_reliable<Target>::value)
        g.out.text(";QStartNoAckMode+");
    } else if (in.take("QStartNoAckMode")) {
      g.no_ack = true;
      g.last_ack = true;
      g.out.text("OK");
    } else if (in.take("qXfer:features:read:target.xml:")) {
      say_xml(g.out, in);
    } else if (in.take("qfThreadInfo")) {
      g.out.put('m');
      bool first = true;
      for (unsigned i = 0; i < Cpus; ++i)
        if (frame_of(i)) {
          if (!first)
            g.out.put(',');
          first = false;
          g.out.number(i + 1);
        }
    } else if (in.take("qsThreadInfo")) {
      g.out.put('l');
    } else if (in.take("qThreadExtraInfo,")) {
      const auto t = in.thread();
      for (const char c : reloco::string_view("CPU "))
        g.out.byte(static_cast<std::uint8_t>(c));
      const std::uint64_t n = t && *t > 0 ? static_cast<std::uint64_t>(*t - 1) : 0;
      for (std::uint64_t unit = n >= 100 ? 100 : n >= 10 ? 10 : 1; unit != 0; unit /= 10)
        g.out.byte(static_cast<std::uint8_t>('0' + n / unit % 10));
    } else if (in.take("qAttached")) {
      g.out.put('1');
    } else if (in.take("qOffsets")) {
      g.out.text("Text=0;Data=0;Bss=0"); // the addresses in the program's file are right: LLDB asks
    } else if (in.take("qC")) {
      g.out.text("QC");
      g.out.number(cpu + 1);
    } else if (in.take("qRcmd,")) {
      monitor(g.out, in);
    }
  }
  [[nodiscard]] static bool mentions(reloco::span<const std::uint8_t> text, reloco::string_view word) noexcept {
    for (detail::gdb_words in(text); !in.empty(); (void)in.next())
      if (detail::gdb_words at = in; at.take(word))
        return true;
    return false;
  }
  static void say_xml(writer &out, detail::gdb_words &in) noexcept {
    const auto offset = in.number();
    const bool comma = in.take(",");
    const auto length = in.number();
    const reloco::string_view xml = Arch::target_xml();
    if (!offset || !comma || !length || *offset > xml.size())
      return refuse(out);
    const std::size_t left = xml.size() - static_cast<std::size_t>(*offset);
    std::size_t n = left < *length ? left : static_cast<std::size_t>(*length);
    n = n < out.room() - 1 ? n : out.room() - 1;
    out.put(n < left ? 'm' : 'l');
    out.text(xml.substr(static_cast<std::size_t>(*offset), n)); // has no character that needs an escape
  }
  void monitor(writer &out, detail::gdb_words &in) const noexcept {
    if constexpr (detail::gdb_has_commands<Target>::value) {
      reloco::array<char, 128> line{};
      std::size_t n = 0;
      while (n < line.size() && !in.empty()) {
        const auto b = in.byte();
        if (!b)
          return refuse(out);
        line[n++] = static_cast<char>(*b);
      }
      const bool known = target_.command(reloco::string_view(line.as_span().first(n)),
                                         [this, &out](reloco::string_view text) noexcept { print(out, text); });
      out.clear();
      if (known)
        out.text("OK");
      else
        refuse(out);
    }
  }

  const Target &target_;
  reloco::guarded_mutex<session, Lock> session_{};
  reloco::array<slot, Cpus> cpus_{};
  reloco::array<shared_point, max_points> points_{};
  mutable std::atomic<std::uint32_t> epoch_{0}; ///< Changes when all CPUs may go on.
  mutable std::atomic<int> alone_{-1};          ///< The CPU that may leave alone.
  mutable std::atomic<bool> trace_{false};      ///< It runs one instruction.
  mutable std::atomic<bool> open_{false};       ///< GDB has the kernel.
  mutable std::atomic<bool> attached_{false};
};

} // namespace structo::debug
