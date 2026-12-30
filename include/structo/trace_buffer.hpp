// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file trace_buffer.hpp
 * @brief A kernel event tracer cheap enough for hot paths: per-CPU, lock-free, fixed-size binary records with
 * timestamps, kept in overwrite ("flight recorder") rings and turned into text later, on another CPU or offline.
 *
 * Logging formats text when the event happens. Tracing stores an event id, a timestamp and up to four integers
 * (`trace_record`, 48 bytes), and formats nothing until someone reads the trace: an event costs one relaxed load to
 * test its category, an atomic add and two compare-and-swaps on uncontended cache lines, and eight stores.
 *
 * - **Writing** (`trace_buffer::emit`) never blocks or fails. Each CPU has its own `trace_ring`; a writer claims the
 *   next index with a `fetch_add`, so an interrupt that traces on the same CPU in the middle of an event is safe (it
 *   simply takes the next index), as are writers on different CPUs sharing a ring when `current_cpu()` is not
 *   stable. When the ring is full the oldest records are overwritten. A writer stalled for a whole lap of the ring
 *   (so that a newer record wants its slot) loses its record rather than corrupting the newer one.
 * - **Reading** (`trace_ring::read`, `trace_merge_reader`) can run concurrently on any CPU. Each slot carries a
 *   sequence number, written before and after the record and only ever moving forward, and a check word over the
 *   record and its position. A reader skips records that were overwritten before or while it read them and counts
 *   them as lost; it never returns a torn record. `trace_merge_reader` merges the per-CPU rings by timestamp.
 * - **Decoding**: a table of `trace_event_desc` (name, microfmt format string, argument signedness), indexed by
 *   event id, turns records into text: `[001] 12.000345: sched_switch: prev=12 next=7`. The same table decodes a
 *   trace exported with `write_trace_file` and reopened with `trace_file::parse`, e.g. by a host tool reading a
 *   crash dump.
 *
 * ## Setup
 *
 * @code
 * #include <structo/trace_buffer.hpp>
 *
 * struct kernel_trace_traits {
 *   static constexpr std::size_t max_cpus = 8;
 *   // The CPU running the caller. Records for CPUs at or above max_cpus are dropped (and counted).
 *   static std::uint32_t current_cpu() noexcept { return arch_current_cpu(); }
 *   // Any monotonic counter; reads should be cheap (CNTVCT_EL0, rdtsc, RISC-V time).
 *   static std::uint64_t timestamp() noexcept { return arch_read_cycle_counter(); }
 * };
 *
 * // 8 CPUs x 4096 records x 64 bytes = 2 MiB, constant-initialized (usable before constructors run).
 * structo::trace_buffer<kernel_trace_traits, 4096> ktrace;
 *
 * // Event ids index the description table; categories (0-63) can be switched on and off at run time.
 * inline constexpr structo::trace_event ev_irq_entry{0, 0};
 * inline constexpr structo::trace_event ev_sched_switch{1, 1};
 * inline constexpr structo::trace_event_desc ktrace_events[] = {
 *     {"irq_entry", "irq={}"},
 *     {"sched_switch", "prev={} next={} prio={}",
 *      {structo::trace_arg_kind::unsigned_int, structo::trace_arg_kind::unsigned_int,
 *       structo::trace_arg_kind::signed_int}},
 * };
 *
 * void on_irq(unsigned irq) { ktrace.emit(ev_irq_entry, irq); }
 * void on_switch(const task &prev, const task &next) { ktrace.emit(ev_sched_switch, prev.id, next.id, next.prio); }
 *
 * void dump_trace(const microfmt::sink &console) {
 *   structo::trace_merge_reader reader(ktrace);
 *   structo::trace_record r;
 *   while (reader.next(r) == structo::trace_read::record) {
 *     microfmt::format_to(console, "{}\n", structo::trace_text{r, ktrace_events, cpu_counter_hz()});
 *   }
 *   if (reader.lost() != 0) {
 *     microfmt::format_to(console, "({} records overwritten)\n", reader.lost());
 *   }
 * }
 * @endcode
 *
 * Requires lock-free 64-bit atomics: 64-bit targets, 32-bit Arm (v7 and later) and x86 have them; 32-bit RISC-V does
 * not.
 *
 * Merging by timestamp is only as good as the clocks: per-CPU counters must be synchronized (they are on current
 * Arm, RISC-V and invariant-TSC x86 systems).
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <microfmt/microfmt.hpp>
#include <reloco/array.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/detail/boot_bytes.hpp>
#include <type_traits>

namespace structo {

/** @brief Most integer arguments one event can carry. */
inline constexpr std::size_t trace_max_args = 4;

/** @brief One event as stored and exported: 48 bytes. */
struct trace_record {
  std::uint64_t timestamp{0};
  std::uint32_t event{0}; ///< Index into the `trace_event_desc` table.
  std::uint16_t cpu{0};   ///< CPU that recorded it.
  std::uint8_t arg_count{0};
  std::uint8_t reserved{0};
  reloco::array<std::uint64_t, trace_max_args> args{}; ///< Signed values are stored sign-extended.
};

/** @brief An event's identity at the call site: its id (table index) and category (0-63, for enabling). */
struct trace_event {
  std::uint32_t id{0};
  std::uint8_t category{0};
};

/** @brief What `trace_ring::read` and `trace_merge_reader::next` produced. */
enum class trace_read : std::uint8_t {
  record,  ///< A record was returned.
  empty,   ///< Nothing newer has been written.
  pending, ///< The next record is still being written (try again, or read with `skip_pending`).
};

/** @brief A reader's position in one ring, plus how many records it has lost to overwriting so far. */
struct trace_cursor {
  std::uint64_t next{0};
  std::uint64_t lost{0};
};

namespace detail {

inline constexpr std::size_t trace_record_words = 6;

/**
 * @brief One ring slot (64 bytes): the record as six words plus a check word, guarded by a sequence that is
 * 2*index+1 while record `index` is written and 2*index+2 once it is complete. The sequence only moves forward.
 */
struct alignas(64) trace_slot {
  std::atomic<std::uint64_t> seq{0};
  reloco::array<std::atomic<std::uint64_t>, trace_record_words> words{};
  std::atomic<std::uint64_t> check{0};
};

/**
 * @brief Mixes a record's words with its ring index. A writer stalled for a whole lap can still be storing into a
 * slot that a newer writer has since filled; the mismatch exposes such a mixed record.
 */
[[nodiscard]] constexpr std::uint64_t trace_check(std::uint64_t index,
                                                  const reloco::array<std::uint64_t, trace_record_words> &w) noexcept {
  std::uint64_t h = (index + 1) * 0x9e3779b97f4a7c15ULL;
  for (std::size_t i = 0; i < trace_record_words; ++i) {
    h = (h ^ w[i]) * 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 31;
  }
  return h;
}

[[nodiscard]] constexpr reloco::array<std::uint64_t, trace_record_words> trace_pack(const trace_record &r) noexcept {
  return {r.timestamp,
          std::uint64_t{r.event} | (std::uint64_t{r.cpu} << 32) | (std::uint64_t{r.arg_count} << 48) |
              (std::uint64_t{r.reserved} << 56),
          r.args[0],
          r.args[1],
          r.args[2],
          r.args[3]};
}

[[nodiscard]] constexpr trace_record trace_unpack(const reloco::array<std::uint64_t, trace_record_words> &w) noexcept {
  trace_record r{};
  r.timestamp = w[0];
  r.event = static_cast<std::uint32_t>(w[1]);
  r.cpu = static_cast<std::uint16_t>(w[1] >> 32);
  r.arg_count = static_cast<std::uint8_t>(w[1] >> 48);
  r.reserved = static_cast<std::uint8_t>(w[1] >> 56);
  r.args = {w[2], w[3], w[4], w[5]};
  return r;
}

/** @brief An argument as stored: integers (signed ones sign-extended), enums, `bool` and pointers. */
template <typename T> [[nodiscard]] std::uint64_t trace_arg(const T &value) noexcept {
  using U = std::remove_cv_t<T>;
  if constexpr (std::is_enum_v<U>) {
    return trace_arg(static_cast<std::underlying_type_t<U>>(value));
  } else if constexpr (std::is_same_v<U, bool>) {
    return value ? 1U : 0U;
  } else if constexpr (std::is_integral_v<U> && std::is_signed_v<U>) {
    return static_cast<std::uint64_t>(static_cast<std::int64_t>(value));
  } else if constexpr (std::is_integral_v<U>) {
    return static_cast<std::uint64_t>(value);
  } else if constexpr (std::is_pointer_v<U> || std::is_null_pointer_v<U>) {
    // Pointers are recorded as their address only, never dereferenced.
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(value));
  } else {
    static_assert(std::is_integral_v<U>, "trace arguments must be integers, enums, bool or pointers");
    return 0;
  }
}

} // namespace detail

/**
 * @brief One overwrite ring of `Capacity` records (a power of two). Any number of writers, any number of readers,
 * each reader with its own `trace_cursor`. Constant-initializable; not copyable or movable.
 */
template <std::size_t Capacity> class trace_ring {
  static_assert(sizeof(detail::trace_slot) == 64, "one slot per cache line");
  static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                "trace_ring needs lock-free 64-bit atomics (writers may run in interrupt context)");
  static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");

public:
  constexpr trace_ring() noexcept = default;
  trace_ring(const trace_ring &) = delete;
  trace_ring &operator=(const trace_ring &) = delete;

  [[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }

  /** @brief Records written since construction (including overwritten ones). */
  [[nodiscard]] std::uint64_t written() const noexcept { return head_.load(std::memory_order_acquire); }

  /** @brief A cursor at the oldest record still held. */
  [[nodiscard]] trace_cursor oldest() const noexcept {
    const std::uint64_t head = written();
    return trace_cursor{head > Capacity ? head - Capacity : 0, 0};
  }
  /** @brief A cursor that only sees records written from now on. */
  [[nodiscard]] trace_cursor newest() const noexcept { return trace_cursor{written(), 0}; }

  /** @brief Appends @p r, overwriting the oldest record when full. Wait-free; safe from interrupts and NMIs. */
  void write(const trace_record &r) const noexcept {
    const std::uint64_t index = head_.fetch_add(1, std::memory_order_relaxed);
    detail::trace_slot &slot = slots_[static_cast<std::size_t>(index & (Capacity - 1))];
    // Claim the slot unless a newer lap already has it (this writer was stalled for a whole lap): then the record
    // is dropped, and readers count it as overwritten.
    const std::uint64_t writing = reloco::wrapping_add(reloco::wrapping_mul(index, std::uint64_t{2}), std::uint64_t{1});
    std::uint64_t current = slot.seq.load(std::memory_order_relaxed);
    do {
      if (current >= writing) {
        return;
      }
    } while (!slot.seq.compare_exchange_weak(current, writing, std::memory_order_relaxed, std::memory_order_relaxed));
    std::atomic_thread_fence(std::memory_order_release);
    const auto words = detail::trace_pack(r);
    for (std::size_t i = 0; i < detail::trace_record_words; ++i) {
      slot.words[i].store(words[i], std::memory_order_relaxed);
    }
    slot.check.store(detail::trace_check(index, words), std::memory_order_relaxed);
    // Publish only if still the owner; a newer lap that claimed the slot meanwhile keeps it.
    std::uint64_t expected = writing;
    slot.seq.compare_exchange_strong(expected, writing + 1, std::memory_order_release, std::memory_order_relaxed);
  }

  /**
   * @brief Reads the record at @p cursor into @p out and advances. Records overwritten before or while being read
   * are skipped and added to `cursor.lost`. With @p skip_pending, a record still being written is skipped (and
   * counted lost) instead of returning `pending` -- for a reader that cannot wait, such as a panic handler.
   */
  [[nodiscard]] trace_read read(trace_cursor &cursor, trace_record &out, bool skip_pending = false) const noexcept {
    for (;;) {
      const std::uint64_t head = written();
      if (head > cursor.next && head - cursor.next > Capacity) {
        cursor.lost += head - Capacity - cursor.next;
        cursor.next = head - Capacity;
      }
      if (cursor.next >= head) {
        return trace_read::empty;
      }
      const detail::trace_slot &slot = slots_[static_cast<std::size_t>(cursor.next & (Capacity - 1))];
      const std::uint64_t committed =
          reloco::wrapping_add(reloco::wrapping_mul(cursor.next, std::uint64_t{2}), std::uint64_t{2});
      const std::uint64_t before = slot.seq.load(std::memory_order_acquire);
      if (before < committed) {
        // Claimed but not finished (or an older lap still visible): the writer is mid-record.
        if (!skip_pending) {
          return trace_read::pending;
        }
        ++cursor.lost;
        ++cursor.next;
        continue;
      }
      reloco::array<std::uint64_t, detail::trace_record_words> words{};
      for (std::size_t i = 0; i < detail::trace_record_words; ++i) {
        words[i] = slot.words[i].load(std::memory_order_relaxed);
      }
      const std::uint64_t check = slot.check.load(std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_acquire);
      const std::uint64_t after = slot.seq.load(std::memory_order_relaxed);
      if (before != committed || after != committed || check != detail::trace_check(cursor.next, words)) {
        ++cursor.lost; // overwritten by a later lap (before or during the copy), or mixed with a stalled writer's
        ++cursor.next;
        continue;
      }
      out = detail::trace_unpack(words);
      ++cursor.next;
      return trace_read::record;
    }
  }

private:
  // The slots hold only atomics: writers claim and fill them through `&self`.
  RELOCO_UNSAFE("only atomics inside") mutable reloco::array<detail::trace_slot, Capacity> slots_ {};
  alignas(64) mutable std::atomic<std::uint64_t> head_{0};
};

/**
 * @brief Per-CPU tracer: `Traits::max_cpus` rings of `CapacityPerCpu` records, an enable mask of 64 categories and
 * a count of dropped events. See the file documentation for `Traits`.
 */
template <typename Traits, std::size_t CapacityPerCpu = 1024> class trace_buffer {
public:
  static constexpr std::size_t max_cpus = Traits::max_cpus;
  static_assert(max_cpus >= 1 && max_cpus <= 65535, "max_cpus must fit trace_record::cpu");
  using ring_type = trace_ring<CapacityPerCpu>;

  /** @brief All categories enabled. */
  constexpr trace_buffer() noexcept = default;
  /** @brief Only the categories set in @p enabled_categories (bit n = category n). */
  constexpr explicit trace_buffer(std::uint64_t enabled_categories) noexcept : enabled_(enabled_categories) {}
  trace_buffer(const trace_buffer &) = delete;
  trace_buffer &operator=(const trace_buffer &) = delete;

  /**
   * @brief Records @p event with up to `trace_max_args` integer, enum, `bool` or pointer arguments, if its category
   * is enabled. Wait-free, never fails.
   */
  template <typename... Args> void emit(const trace_event &event, const Args &...args) const noexcept {
    static_assert(sizeof...(Args) <= trace_max_args, "at most trace_max_args arguments per event");
    if (!enabled(event.category)) {
      return;
    }
    const std::uint32_t cpu = Traits::current_cpu();
    if (cpu >= max_cpus) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    trace_record r{};
    r.timestamp = Traits::timestamp();
    r.event = event.id;
    r.cpu = static_cast<std::uint16_t>(cpu);
    r.arg_count = static_cast<std::uint8_t>(sizeof...(Args));
    r.args = reloco::array<std::uint64_t, trace_max_args>{detail::trace_arg(args)...};
    rings_[cpu].write(r);
  }

  [[nodiscard]] bool enabled(std::uint8_t category) const noexcept {
    return category < 64 && (enabled_.load(std::memory_order_relaxed) & (std::uint64_t{1} << category)) != 0;
  }
  void enable(std::uint8_t category) const noexcept {
    if (category < 64) {
      enabled_.fetch_or(std::uint64_t{1} << category, std::memory_order_relaxed);
    }
  }
  void disable(std::uint8_t category) const noexcept {
    if (category < 64) {
      enabled_.fetch_and(~(std::uint64_t{1} << category), std::memory_order_relaxed);
    }
  }
  /** @brief Replaces the whole mask; 0 stops tracing, e.g. to freeze the rings before dumping them. */
  void set_enabled_categories(std::uint64_t mask) const noexcept { enabled_.store(mask, std::memory_order_relaxed); }
  [[nodiscard]] std::uint64_t enabled_categories() const noexcept { return enabled_.load(std::memory_order_relaxed); }

  /** @brief Events dropped because `current_cpu()` was out of range. */
  [[nodiscard]] std::uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }

  [[nodiscard]] const ring_type &ring(std::size_t cpu) const noexcept RELOCO_LIFETIMEBOUND { return rings_[cpu]; }

private:
  reloco::array<ring_type, max_cpus> rings_{};
  mutable std::atomic<std::uint64_t> enabled_{~std::uint64_t{0}};
  mutable std::atomic<std::uint64_t> dropped_{0};
};

/**
 * @brief Reads all CPUs of a `trace_buffer` in timestamp order (a k-way merge: one staged record per CPU). Starts at
 * the oldest records still held, or with `from_now` only at records written after construction.
 */
template <typename Buffer> class RELOCO_POINTER trace_merge_reader {
public:
  explicit trace_merge_reader(const Buffer &buffer RELOCO_LIFETIMEBOUND, bool from_now = false) noexcept
      : buffer_(buffer) {
    for (std::size_t cpu = 0; cpu < Buffer::max_cpus; ++cpu) {
      cursors_[cpu] = from_now ? buffer.ring(cpu).newest() : buffer.ring(cpu).oldest();
    }
  }

  /**
   * @brief The next record across all CPUs. `pending` means no record is ready but some CPU is mid-write; with
   * @p skip_pending such records are skipped instead (see `trace_ring::read`).
   */
  [[nodiscard]] trace_read next(trace_record &out, bool skip_pending = false) noexcept {
    bool any_pending = false;
    std::size_t best = Buffer::max_cpus;
    for (std::size_t cpu = 0; cpu < Buffer::max_cpus; ++cpu) {
      if (!staged_valid_[cpu]) {
        const trace_read got = buffer_.ring(cpu).read(cursors_[cpu], staged_[cpu], skip_pending);
        staged_valid_[cpu] = got == trace_read::record;
        any_pending = any_pending || got == trace_read::pending;
      }
      if (staged_valid_[cpu] && (best == Buffer::max_cpus || staged_[cpu].timestamp < staged_[best].timestamp)) {
        best = cpu;
      }
    }
    if (best == Buffer::max_cpus) {
      return any_pending ? trace_read::pending : trace_read::empty;
    }
    out = staged_[best];
    staged_valid_[best] = false;
    return trace_read::record;
  }

  /** @brief Records lost to overwriting (or skipped while pending) on all CPUs so far. */
  [[nodiscard]] std::uint64_t lost() const noexcept {
    std::uint64_t total = 0;
    for (const trace_cursor &c : cursors_) {
      total += c.lost;
    }
    return total;
  }

private:
  const Buffer &buffer_;
  reloco::array<trace_cursor, Buffer::max_cpus> cursors_{};
  reloco::array<trace_record, Buffer::max_cpus> staged_{};
  reloco::array<bool, Buffer::max_cpus> staged_valid_{};
};

// ============================================================================
// Decoding
// ============================================================================

/** @brief How an argument is shown: as unsigned or as sign-extended signed. */
enum class trace_arg_kind : std::uint8_t { unsigned_int, signed_int };

/** @brief One entry of the event table: name, microfmt format string for the arguments, and their kinds. */
struct trace_event_desc {
  microfmt::string_view name;
  microfmt::string_view format;
  reloco::array<trace_arg_kind, trace_max_args> kinds{};
};

/**
 * @brief Writes @p r as `[cpu] time: name: <format applied to the arguments>`. With @p clock_hz (the timestamp
 * counter's frequency) the time is in seconds with microseconds, otherwise raw ticks. An event id outside
 * @p events is written as `event <id>:` followed by its arguments in hex.
 */
inline void write_trace_record(const microfmt::sink &out, const trace_record &r,
                               reloco::span<const trace_event_desc> events, std::uint64_t clock_hz = 0) noexcept {
  microfmt::format_to(out, "[{:03}] ", r.cpu);
  if (clock_hz != 0) {
    const std::uint64_t micros = (r.timestamp % clock_hz) * 1000000U / clock_hz;
    microfmt::format_to(out, "{}.{:06}: ", r.timestamp / clock_hz, micros);
  } else {
    microfmt::format_to(out, "{}: ", r.timestamp);
  }
  const std::size_t argc = r.arg_count <= trace_max_args ? r.arg_count : trace_max_args;
  if (r.event >= events.size()) {
    microfmt::format_to(out, "event {}:", r.event);
    for (std::size_t i = 0; i < argc; ++i) {
      microfmt::format_to(out, " {:#x}", r.args[i]);
    }
    return;
  }
  const trace_event_desc &desc = events[r.event];
  out.write(desc.name);
  out.write(": ");
  // The arguments as the event's descriptor types them: signed ones are converted into signed_args first.
  reloco::array<std::int64_t, trace_max_args> signed_args{};
  for (std::size_t i = 0; i < argc; ++i)
    signed_args[i] = static_cast<std::int64_t>(r.args[i]);
  microfmt::dynamic_format_args<trace_max_args> args;
  for (std::size_t i = 0; i < argc; ++i) {
    const bool pushed = desc.kinds[i] == trace_arg_kind::signed_int ? args.push(signed_args[i]) : args.push(r.args[i]);
    RELOCO_ASSERT(pushed, "trace_max_args bounds argc");
  }
  microfmt::vformat_args_to(out, desc.format, args);
}

/** @brief `{}`-formattable `write_trace_record`. The referenced record and table must outlive the view. */
struct trace_text {
  const trace_record &record;
  reloco::span<const trace_event_desc> events;
  std::uint64_t clock_hz{0};
};

// ============================================================================
// Binary export ("STRCTRC1"): a 32-byte header, then 48-byte records, all little-endian
// ============================================================================

inline constexpr std::size_t trace_file_header_size = 32;
inline constexpr std::size_t trace_file_record_size = 48;
inline constexpr std::uint32_t trace_file_version = 1;
/** @brief `"STRCTRC1"` read as a little-endian 64-bit integer. */
inline constexpr std::uint64_t trace_file_magic = 0x3143525443525453ULL;

namespace detail {

template <std::size_t N>
constexpr void trace_put_le(reloco::array<char, N> &buf, std::size_t offset, std::uint64_t value,
                            std::size_t bytes) noexcept {
  for (std::size_t i = 0; i < bytes; ++i) {
    buf[offset + i] = static_cast<char>(static_cast<unsigned char>((value >> (8 * i)) & 0xFF));
  }
}

} // namespace detail

/** @brief Writes the file header: the timestamp clock's frequency (0 if unknown) and the number of CPUs. */
inline void write_trace_file_header(const microfmt::sink &out, std::uint64_t clock_hz,
                                    std::uint32_t cpu_count) noexcept {
  reloco::array<char, trace_file_header_size> buf{};
  detail::trace_put_le(buf, 0, trace_file_magic, 8);
  detail::trace_put_le(buf, 8, trace_file_version, 4);
  detail::trace_put_le(buf, 12, trace_file_record_size, 4);
  detail::trace_put_le(buf, 16, clock_hz, 8);
  detail::trace_put_le(buf, 24, cpu_count, 4);
  out.write(microfmt::string_view(buf.data(), buf.size()));
}

/** @brief Writes one record in the file's 48-byte little-endian layout. */
inline void write_trace_file_record(const microfmt::sink &out, const trace_record &r) noexcept {
  reloco::array<char, trace_file_record_size> buf{};
  const auto words = detail::trace_pack(r);
  for (std::size_t i = 0; i < detail::trace_record_words; ++i) {
    detail::trace_put_le(buf, 8 * i, words[i], 8);
  }
  out.write(microfmt::string_view(buf.data(), buf.size()));
}

/**
 * @brief Drains @p reader (e.g. a `trace_merge_reader`) into a complete trace file; returns the record count.
 * Records still being written are skipped, so this also works from a panic handler.
 */
template <typename Reader>
std::uint64_t write_trace_file(const microfmt::sink &out, Reader &reader, std::uint64_t clock_hz,
                               std::uint32_t cpu_count) noexcept {
  write_trace_file_header(out, clock_hz, cpu_count);
  std::uint64_t count = 0;
  trace_record r{};
  while (reader.next(r, true) == trace_read::record) {
    write_trace_file_record(out, r);
    ++count;
  }
  return count;
}

/** @brief A trace file in memory, as written by `write_trace_file`. A trailing partial record is ignored. */
class trace_file {
public:
  /** @brief Validates the header: `invalid_argument` for a wrong magic, version or record size. */
  [[nodiscard]] static reloco::result<trace_file>
  parse(reloco::span<const std::byte> bytes RELOCO_LIFETIMEBOUND) noexcept {
    namespace bb = structo::boot::detail;
    auto magic = bb::read_le_at<std::uint64_t>(bytes, 0);
    auto version = bb::read_le_at<std::uint32_t>(bytes, 8);
    auto record_size = bb::read_le_at<std::uint32_t>(bytes, 12);
    auto clock_hz = bb::read_le_at<std::uint64_t>(bytes, 16);
    auto cpu_count = bb::read_le_at<std::uint32_t>(bytes, 24);
    if (!magic || !version || !record_size || !clock_hz || !cpu_count) {
      return reloco::unexpected(reloco::error::out_of_bounds);
    }
    if (*magic != trace_file_magic || *version != trace_file_version || *record_size != trace_file_record_size) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    trace_file f;
    f.bytes_ = bytes;
    f.clock_hz_ = *clock_hz;
    f.cpu_count_ = *cpu_count;
    f.size_ = (bytes.size() - trace_file_header_size) / trace_file_record_size;
    return f;
  }

  [[nodiscard]] std::uint64_t clock_hz() const noexcept { return clock_hz_; }
  [[nodiscard]] std::uint32_t cpu_count() const noexcept { return cpu_count_; }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }

  /** @brief Record @p index; `out_of_bounds` past `size()`. */
  [[nodiscard]] reloco::result<trace_record> at(std::size_t index) const noexcept {
    if (index >= size_) {
      return reloco::unexpected(reloco::error::out_of_bounds);
    }
    const std::size_t base = trace_file_header_size + index * trace_file_record_size;
    reloco::array<std::uint64_t, detail::trace_record_words> words{};
    for (std::size_t i = 0; i < detail::trace_record_words; ++i) {
      auto w = structo::boot::detail::read_le_at<std::uint64_t>(bytes_, base + 8 * i);
      if (!w) {
        return reloco::unexpected(w.error());
      }
      words[i] = *w;
    }
    return detail::trace_unpack(words);
  }

private:
  trace_file() noexcept = default;
  reloco::span<const std::byte> bytes_{};
  std::uint64_t clock_hz_{0};
  std::uint32_t cpu_count_{0};
  std::size_t size_{0};
};

} // namespace structo

namespace microfmt {

template <> struct formatter<structo::trace_text> {
  constexpr void parse(format_parse_context &) noexcept {}
  void format(const structo::trace_text &t, const sink &out) const noexcept {
    structo::write_trace_record(out, t.record, t.events, t.clock_hz);
  }
};

} // namespace microfmt
