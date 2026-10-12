// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file log_ring_sink.hpp
 * @brief microfmt "extended" log sink that stores each record as a self-contained frame in an external
 * reloco byte ring buffer, for a reader (log daemon, console pump, crash dump) to drain later.
 *
 * Every record is one ring *frame*, encoded directly into the `char` ring -- there are no pointers into the
 * writer's memory, so a record stays valid after its producer (and its strings) are gone:
 *
 * @code
 *   +------------------+-------------+-----------------------------------------+
 *   | log_ring_header  | written tag | text: logger name | file name | message |
 *   +------------------+-------------+-----------------------------------------+
 *   <------------------------- header.frame_size bytes ------------------------->
 * @endcode
 *
 * - **header** (`log_ring_header`): a fixed-size trivially-copyable struct with the frame magic and size, a
 *   sequence number, the level, timestamp, the `log_meta` (pid/tid/cpu/flags), the source line/column and the
 *   lengths of the three text parts. It contains no arrays and no pointers.
 * - **written tag** (`log_ring_written_tag`): a 32-bit marker stored between the header and the text. It is
 *   the last thing the reader checks; a frame without it is reported as corrupt instead of being decoded.
 * - **text**: the three strings concatenated without separators or terminators (lengths are in the header).
 *   Because the ring may wrap, the reader receives the text as two spans (see @ref log_ring_text).
 *
 * The ring is *external storage*: the sink holds a reference to `reloco::detail::unowned_ring_base<char>`, so
 * you can back it with `inline_ring_buffer`, `outline_ring_buffer` over a static array or reserved memory,
 * etc., and the same ring can be handed to a crash-dump reader. The sink is templated on a `Lock` (anything
 * with `lock()`/`unlock()`, e.g. `reloco::spin_lock`) that protects the ring *and the sink's counters*. The
 * lock is exposed through @ref log_ring_sink::lock: **readers must take it** while they pump the ring.
 *
 * Behaviour on a full ring follows the `microfmt::log::log_meta::can_wait()` flag of the record:
 * - **no-wait** (IRQ, early boot): the oldest *whole* frames are evicted until the new one fits. Every
 *   eviction is counted (`stats().overwritten_messages`, `overwritten_bytes`) and the sequence number lets the
 *   reader see the gap. Nothing is ever shredded: the ring always starts on a frame boundary.
 * - **can-wait** (thread): the fan-out sink has already waited for space using `full()`. If space raced away
 *   anyway, the *new* record is dropped (`stats().dropped`) instead of overwriting older data.
 *
 * `full(msg)` and `space_needed(msg)` report exactly how many bytes the frame for `msg` needs, so a fan-out
 * can wait for the reader to free that much.
 *
 * @code
 * // External storage for the ring: a static (or reserved-memory) byte array owned by the platform.
 * static char log_storage[16 * 1024];
 * // A ring view over that storage. Any reloco ring derived from unowned_ring_base<char> works.
 * reloco::outline_ring_buffer<char> ring(reloco::span<char>(log_storage));
 *
 * // The sink: first arg is the external ring, Lock (here spin_lock) is the IRQ-safe lock guarding it.
 * structo::log_ring_sink<reloco::spin_lock> sink(ring);
 *
 * // Plug it into microfmt: the tag selects the traits specialization defined at the end of this file.
 * microfmt::log::extended_log_sink s(structo::log_ring_sink_tag<reloco::spin_lock>{}, sink,
 *                                    microfmt::log::level::info);   // level: minimum level to store
 *
 * // Reader (log daemon). The sink's lock is the ring's lock: hold it while reading, but do the slow work
 * // (UART output, disk write) after releasing it.
 * for (;;) {
 *   bool got = false;
 *   char line[160];
 *   std::size_t n = 0;
 *   sink.lock().lock();
 *   auto r = sink.read_one([&](const structo::log_ring_header &h, structo::log_ring_text text) {
 *     // Copy the message part (offset after name+file) out of the wrapped text while we hold the lock.
 *     n = text.copy_to(h.name_len + h.file_len, reloco::span<char>(line));
 *     got = true;
 *   });
 *   sink.lock().unlock();
 *   if (!r || !*r) break;          // error (corruption was cleared) or ring empty
 *   if (got) uart_write(line, n);  // lock is no longer held here
 *   sink.notify_space();           // wake can-wait writers; must be called WITHOUT the lock (see below)
 * }
 * @endcode
 */

#if __cplusplus < 202002L && !defined(_MSVC_LANG)
#error "structo/log_ring_sink.hpp needs C++20 (microfmt's extended log sinks use concepts)"
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <microfmt/log/extended_sink.hpp>
#include <reloco/array.hpp>
#include <reloco/ring_buffer.hpp>
#include <reloco/span.hpp>
#include <type_traits>
#include <utility>

namespace structo {

/** @brief Frame-start marker stored in every @ref log_ring_header (ASCII "LOGR"). */
inline constexpr std::uint32_t log_ring_magic = 0x52474F4CU;

/** @brief Size in bytes of the "written" tag stored between the header and the text of a complete frame. */
inline constexpr std::size_t log_ring_written_tag_size = 4;

/** @brief The "written" tag bytes (ASCII "WEND"): byte-exact, so it has no endianness. */
inline constexpr reloco::array<char, log_ring_written_tag_size> log_ring_written_tag{{'W', 'E', 'N', 'D'}};

/**
 * @brief Fixed-size frame header, copied byte-for-byte into the ring.
 *
 * Trivially copyable, no pointers and no arrays. The text it describes follows the written tag in the ring.
 */
struct log_ring_header {
  /** @brief Always @ref log_ring_magic in a valid frame. */
  std::uint32_t magic{log_ring_magic};
  /** @brief Total frame size in ring bytes: header + written tag + all three text parts. */
  std::uint32_t frame_size{0};
  /** @brief Per-sink sequence number; a jump between consecutive frames means records were overwritten. */
  std::uint32_t seq{0};
  /** @brief Source line (0 when unknown). */
  std::uint32_t line{0};
  /** @brief Source column (0 when unknown). */
  std::uint32_t column{0};
  /** @brief Length of the message text in bytes. */
  std::uint32_t message_len{0};
  /** @brief Record timestamp. */
  microfmt::instant time{};
  /** @brief Execution context of the writer (pid, tid, cpu, flags). */
  microfmt::log::log_meta meta{};
  /** @brief Length of the logger-name text in bytes. */
  std::uint16_t name_len{0};
  /** @brief Length of the source-file-name text in bytes. */
  std::uint16_t file_len{0};
  /** @brief `microfmt::log::level` as an integer. */
  std::uint8_t lvl{0};

  /** @brief Level of the record. */
  [[nodiscard]] constexpr microfmt::log::level level() const noexcept { return static_cast<microfmt::log::level>(lvl); }
  /** @brief Total number of text bytes (name + file + message). */
  [[nodiscard]] constexpr std::size_t text_len() const noexcept {
    return static_cast<std::size_t>(name_len) + file_len + message_len;
  }
};

static_assert(std::is_trivially_copyable_v<log_ring_header>, "the header is copied into the ring as raw bytes");

/**
 * @brief The text area of a frame as the up-to-two contiguous pieces it occupies in the ring.
 *
 * The three strings are concatenated; use the lengths in @ref log_ring_header to split them. Valid only while
 * the reader still holds the sink's lock (the callback of `read_one`).
 */
struct log_ring_text {
  reloco::span<const char> first{};
  reloco::span<const char> second{};

  /** @brief Total bytes of text. */
  [[nodiscard]] constexpr std::size_t size() const noexcept { return first.size() + second.size(); }

  /**
   * @brief Copies bytes starting at text offset @p offset into @p dest, up to `dest.size()`.
   * @return Number of bytes copied (0 if @p offset is past the end).
   */
  [[nodiscard]] std::size_t copy_to(std::size_t offset, reloco::span<char> dest) const noexcept {
    std::size_t copied = 0;
    std::size_t skip = offset;
    for (const auto part : {first, second}) {
      if (skip >= part.size()) {
        skip -= part.size();
        continue;
      }
      const std::size_t n = std::min(part.size() - skip, dest.size() - copied);
      const auto src = part.subspan(skip, n);
      const auto dst = dest.subspan(copied, n);
      std::copy(src.begin(), src.end(), dst.begin());
      copied += n;
      skip = 0;
    }
    return copied;
  }
};

/** @brief Counters kept by a @ref log_ring_sink. Read them under the sink's lock. */
struct log_ring_stats {
  /** @brief Frames written to the ring. */
  std::uint64_t written{0};
  /** @brief Older frames evicted to make room for a no-wait record. */
  std::uint64_t overwritten_messages{0};
  /** @brief Ring bytes freed by those evictions. */
  std::uint64_t overwritten_bytes{0};
  /** @brief Records not stored: can-wait records that found no space, or ones that can never fit. */
  std::uint64_t dropped{0};
  /** @brief Frames the reader found corrupt (bad written tag or inconsistent header). */
  std::uint64_t corrupt{0};
  /** @brief Records whose text was truncated to fit the ring. */
  std::uint64_t truncated{0};
};

/** @brief Tag selecting the `extended_log_sink_traits` specialization of a @ref log_ring_sink. */
template <typename Lock> struct log_ring_sink_tag {};

/**
 * @brief Extended log sink that stores typed records (header + written tag + text) in an external ring.
 *
 * @tparam Lock Lockable (`lock()`/`unlock()`) protecting the ring and the sink's counters. It is exposed by
 *         @ref lock; readers take it while draining.
 *
 * The ring must be used only through this sink and under its lock once the sink is attached.
 */
template <typename Lock> class log_ring_sink {
public:
  using lock_type = Lock;
  using ring_type = reloco::detail::unowned_ring_base<char>;

  /** @brief Ring bytes taken by the header and the written tag of every frame. */
  static constexpr std::size_t frame_overhead = sizeof(log_ring_header) + log_ring_written_tag_size;

  /** @param ring External ring storage; must outlive the sink. */
  explicit log_ring_sink(ring_type &ring RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept
      : ring_(ring) {}

  log_ring_sink(const log_ring_sink &) = delete;
  log_ring_sink &operator=(const log_ring_sink &) = delete;

  /** @brief The lock protecting the ring; readers take it while pumping messages. */
  [[nodiscard]] Lock &lock() noexcept RELOCO_LIFETIMEBOUND { return lock_; }

  /** @brief The underlying ring, for readers. Touch it only while holding @ref lock. */
  [[nodiscard]] ring_type &ring() noexcept RELOCO_LIFETIMEBOUND { return ring_; }

  /** @brief Counters. Call with @ref lock held. */
  [[nodiscard]] const log_ring_stats &stats() const noexcept { return stats_; }

  /**
   * @brief Number of ring bytes the frame for @p msg occupies (after any truncation needed to fit the ring),
   * or 0 if even an empty-text frame cannot fit.
   */
  [[nodiscard]] std::size_t space_needed(const microfmt::log::extended_log_msg &msg) const noexcept {
    const plan p = make_plan(msg);
    return p.ok ? p.frame_size : 0;
  }

  /**
   * @brief Whether storing @p msg would need to wait (can-wait) or overwrite (no-wait): the free space is
   * smaller than @ref space_needed. Takes the lock itself.
   */
  [[nodiscard]] bool full_impl(const microfmt::log::extended_log_msg &msg) noexcept {
    const plan p = make_plan(msg);
    if (!p.ok) {
      return false; // can never fit: waiting would not help, log_impl drops it
    }
    guard g(lock_);
    return ring_.free_space() < p.frame_size;
  }

  /** @brief Stores @p msg. Takes the lock itself; see the file comment for the full-ring policy. */
  void log_impl(const microfmt::log::extended_log_msg &msg) noexcept {
    const plan p = make_plan(msg);

    log_ring_header h{};
    h.frame_size = static_cast<std::uint32_t>(p.frame_size);
    h.line = msg.loc.line();
    h.column = msg.loc.column();
    h.message_len = static_cast<std::uint32_t>(p.msg_len);
    h.time = msg.time;
    h.meta = msg.meta;
    h.name_len = static_cast<std::uint16_t>(p.name_len);
    h.file_len = static_cast<std::uint16_t>(p.file_len);
    h.lvl = static_cast<std::uint8_t>(msg.lvl);

    const reloco::array<reloco::span<const char>, 4> parts{
        {reloco::span<const char>(log_ring_written_tag.data(), log_ring_written_tag.size()),
         reloco::span<const char>(msg.logger_name.data(), p.name_len),
         reloco::span<const char>(p.file, p.file_len), reloco::span<const char>(msg.payload.data(), p.msg_len)}};

    guard g(lock_);
    if (!p.ok) {
      ++stats_.dropped;
      return;
    }
    if (p.truncated) {
      ++stats_.truncated;
    }
    if (ring_.free_space() < p.frame_size) {
      if (msg.meta.can_wait()) {
        ++stats_.dropped;
        return;
      }
      evict_for(p.frame_size);
    }
    h.seq = next_seq_++;
    // Space is guaranteed now, so the "evicting" writer never has to evict (and never shreds a frame).
    if (ring_.try_write_frame_evicting(h, parts, &validate).has_value()) {
      ++stats_.written;
    } else {
      ++stats_.dropped;
    }
  }

  /**
   * @brief Decodes and consumes the oldest frame. **Caller must hold @ref lock.**
   *
   * @param fn `void(const log_ring_header &, log_ring_text)`; called with the lock held, only for frames
   *        whose written tag is intact. Copy what you need and return quickly.
   * @return `true` if a frame was consumed (even a corrupt one, which is counted in `stats().corrupt` and
   *         not passed to @p fn), `false` if the ring is empty, or an error if the ring head was corrupt
   *         (the ring is then cleared to resynchronise).
   */
  template <typename Fn> [[nodiscard]] reloco::result<bool> read_one(Fn &&fn) noexcept {
    auto res = ring_.template try_consume_frame<log_ring_header>(
        &validate, [&](const log_ring_header &h, reloco::span<const char> c1, reloco::span<const char> c2) {
          if (!take_tag(c1, c2)) {
            ++stats_.corrupt;
            return;
          }
          fn(h, log_ring_text{c1, c2});
        });
    if (!res) {
      ++stats_.corrupt;
    }
    return res;
  }

  /** @brief Registers the callback used by @ref notify_space (e.g. `fanout_log_sink::notifier()`). */
  void set_space_notifier(microfmt::log::space_notifier n) noexcept { notifier_ = n; }

  /**
   * @brief Tells waiting writers that space was freed. Call it **without** @ref lock held: a fan-out takes its
   * own channel lock before calling `full()`/`log()` (which take this sink's lock), so notifying under the
   * sink's lock would invert the order.
   */
  void notify_space() const noexcept { notifier_.notify(); }

private:
  struct guard {
    explicit guard(Lock &l) noexcept : l_(l) { l_.lock(); }
    ~guard() noexcept { l_.unlock(); }
    guard(const guard &) = delete;
    guard &operator=(const guard &) = delete;
    Lock &l_;
  };

  struct plan {
    bool ok{false};
    bool truncated{false};
    const char *file{""};
    std::size_t name_len{0};
    std::size_t file_len{0};
    std::size_t msg_len{0};
    std::size_t frame_size{0};
  };

  // Clips name, file and message (in that priority) so the frame fits the ring capacity.
  [[nodiscard]] plan make_plan(const microfmt::log::extended_log_msg &msg) const noexcept {
    plan p;
    const std::size_t cap = std::min<std::size_t>(ring_.capacity(), 0xFFFFFFFFU);
    if (cap < frame_overhead) {
      return p;
    }
    p.file = msg.loc.file_name() != nullptr ? msg.loc.file_name() : "";
    std::size_t budget = cap - frame_overhead;
    const std::size_t want_name = msg.logger_name.size();
    const std::size_t want_file = std::char_traits<char>::length(p.file);
    const std::size_t want_msg = msg.payload.size();

    p.name_len = std::min<std::size_t>({want_name, budget, 0xFFFFU});
    budget -= p.name_len;
    p.file_len = std::min<std::size_t>({want_file, budget, 0xFFFFU});
    budget -= p.file_len;
    p.msg_len = std::min<std::size_t>({want_msg, budget, 0xFFFFFFFFU});
    p.truncated = p.name_len != want_name || p.file_len != want_file || p.msg_len != want_msg;
    p.frame_size = frame_overhead + p.name_len + p.file_len + p.msg_len;
    p.ok = true;
    return p;
  }

  // Frame-size validator shared by the writer (eviction), the reader and our own eviction.
  [[nodiscard]] static std::pair<bool, std::size_t> validate(const log_ring_header &h) noexcept {
    const bool ok = h.magic == log_ring_magic && h.frame_size >= frame_overhead &&
                    h.frame_size == frame_overhead + h.text_len();
    return {ok, ok ? h.frame_size : 0};
  }

  // Drops whole oldest frames, counting each, until 'needed' bytes are free.
  void evict_for(std::size_t needed) noexcept {
    while (ring_.free_space() < needed) {
      const auto hdr = ring_.template try_peek_object<log_ring_header>();
      if (!hdr || !validate(*hdr).first) {
        // Unparseable head: resynchronise by dropping everything rather than leaving a shredded frame.
        stats_.overwritten_bytes += ring_.size();
        ++stats_.corrupt;
        ring_.clear();
        return;
      }
      ring_.consume(hdr->frame_size);
      ++stats_.overwritten_messages;
      stats_.overwritten_bytes += hdr->frame_size;
    }
  }

  // Checks the written tag at the front of the (possibly wrapped) payload and removes it from the spans.
  [[nodiscard]] static bool take_tag(reloco::span<const char> &c1, reloco::span<const char> &c2) noexcept {
    if (c1.size() + c2.size() < log_ring_written_tag_size) {
      return false;
    }
    std::size_t i = 0;
    bool match = true;
    for (const char expected : log_ring_written_tag) {
      const char got = i < c1.size() ? c1[i] : c2[i - c1.size()];
      match = match && got == expected;
      ++i;
    }
    if (c1.size() >= log_ring_written_tag_size) {
      c1 = c1.subspan(log_ring_written_tag_size);
    } else {
      c2 = c2.subspan(log_ring_written_tag_size - c1.size());
      c1 = {};
    }
    return match;
  }

  ring_type &ring_;
  Lock lock_{};
  log_ring_stats stats_{};
  std::uint32_t next_seq_{0};
  microfmt::log::space_notifier notifier_{};
};

} // namespace structo

namespace microfmt::log {

/** @brief Plugs @ref structo::log_ring_sink into `extended_log_sink` / `fanout_log_sink`. */
template <typename Lock> struct extended_log_sink_traits<structo::log_ring_sink_tag<Lock>> {
  using context_type = structo::log_ring_sink<Lock>;
  static void log(value_ref<context_type> c, const extended_log_msg &m) noexcept { c->log_impl(m); }
  static bool full(value_ref<context_type> c, const extended_log_msg &m) noexcept { return c->full_impl(m); }
};

} // namespace microfmt::log
