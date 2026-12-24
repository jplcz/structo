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
 *   +---------------------+-------------+-----------------------------------------+
 *   | packed header       | written tag | text: logger name | file name | message |
 *   +---------------------+-------------+-----------------------------------------+
 *   <------ header bytes ---------- + 4 + name_len + file_len + message_len ------->
 * @endcode
 *
 * - **header**: a *packed* encoding (`log_ring_header_codec`, LEB128 varints, typically ~20 bytes) of a sequence
 *   number, the level, timestamp, the `log_meta` (pid/tid/cpu/flags), the source line/column and the lengths of
 *   the three text parts. Readers get it decoded as `log_ring_header`. No pointers, no arrays, no padding.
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
 * An optional **sync hook** (`set_sync`, @ref log_ring_sync) is called once after every stored record, under the
 * lock, with what the write did (frame size, "ring was empty", evictions) so you can mirror the ring to the
 * outside, e.g. publish the byte count in shared memory and IPI a VM when the log becomes non-empty.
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
#include <microfmt/log/extended_sink.hpp>
#include <reloco/array.hpp>
#include <reloco/duration.hpp>
#include <reloco/packed_header.hpp>
#include <reloco/ring_buffer.hpp>
#include <reloco/span.hpp>
#include <reloco/value_ptr.hpp>
#include <string_view>
#include <type_traits>
#include <utility>

namespace structo {

/** @brief Sync byte that starts every encoded header; lets the decoder reject garbage. */
inline constexpr std::uint8_t log_ring_sync_byte = 0xA7;

/** @brief Size in bytes of the "written" tag stored between the header and the text of a complete frame. */
inline constexpr std::size_t log_ring_written_tag_size = 4;

/** @brief The "written" tag bytes (ASCII "WEND"): byte-exact, so it has no endianness. */
inline constexpr reloco::array<char, log_ring_written_tag_size> log_ring_written_tag{{'W', 'E', 'N', 'D'}};

/**
 * @brief Decoded form of a frame header (what readers see).
 *
 * In the ring it is stored *packed* by @ref log_ring_header_codec: varints, no padding, no pointers, no
 * arrays. The text it describes follows the written tag in the ring.
 */
struct log_ring_header {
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

/**
 * @brief Packed header codec for the ring's packed-frame API (see `reloco/packed_header.hpp`).
 *
 * Encoding (all integers are LEB128 varints, so typical values cost 1 byte):
 * `sync byte | level | seq | pid | tid | cpu+1 | flags | time secs | time nanos | line | column |
 *  name_len | file_len | message_len`. `cpu` is stored plus one (mod 2^32) so `no_cpu` encodes as 0.
 * The frame size is not stored: it is the encoded header + written tag + the three text lengths.
 */
struct log_ring_header_codec {
  using header_type = log_ring_header;
  /** @brief Worst case: sync + level + 12 varints of at most 10 bytes (bound is generous, not tight). */
  static constexpr std::size_t max_header_size = 64;

  static void encode(const log_ring_header &h, reloco::packed_writer &w) noexcept {
    const reloco::duration since_epoch = h.time.duration_since(microfmt::instant{});
    w.put_u8(log_ring_sync_byte);
    w.put_u8(h.lvl);
    w.put_varint(h.seq);
    w.put_varint(h.meta.pid);
    w.put_varint(h.meta.tid);
    w.put_varint(static_cast<std::uint32_t>(h.meta.cpu + 1U));
    w.put_varint(h.meta.flags);
    w.put_varint(since_epoch.as_secs());
    w.put_varint(since_epoch.subsec_nanos());
    w.put_varint(h.line);
    w.put_varint(h.column);
    w.put_varint(h.name_len);
    w.put_varint(h.file_len);
    w.put_varint(h.message_len);
  }

  static bool decode(reloco::packed_reader &r, log_ring_header &h) noexcept {
    if (r.get_u8() != log_ring_sync_byte) {
      r.set_invalid();
    }
    h.lvl = r.get_u8();
    h.seq = narrow(r, 0xFFFFFFFFU);
    h.meta.pid = narrow(r, 0xFFFFFFFFU);
    h.meta.tid = narrow(r, 0xFFFFFFFFU);
    h.meta.cpu = static_cast<std::uint32_t>(narrow(r, 0xFFFFFFFFU) - 1U);
    h.meta.flags = narrow(r, 0xFFFFFFFFU);
    const std::uint64_t secs = r.get_varint();
    const std::uint64_t nanos = r.get_varint();
    h.line = narrow(r, 0xFFFFFFFFU);
    h.column = narrow(r, 0xFFFFFFFFU);
    h.name_len = static_cast<std::uint16_t>(narrow(r, 0xFFFFU));
    h.file_len = static_cast<std::uint16_t>(narrow(r, 0xFFFFU));
    h.message_len = narrow(r, 0xFFFFFFFFU);
    if (nanos >= reloco::duration::nanos_per_sec || h.lvl > static_cast<std::uint8_t>(microfmt::log::level::off)) {
      r.set_invalid();
    }
    if (r.ok()) {
      h.time = microfmt::instant{} + (reloco::duration::from_secs(secs) + reloco::duration::from_nanos(nanos));
    }
    return r.ok();
  }

  static std::size_t frame_size(const log_ring_header &h, std::size_t header_bytes) noexcept {
    return header_bytes + log_ring_written_tag_size + h.text_len();
  }

private:
  // Reads a varint and flags the header invalid if it exceeds the field's range.
  [[nodiscard]] static std::uint32_t narrow(reloco::packed_reader &r, std::uint32_t max) noexcept {
    const std::uint64_t v = r.get_varint();
    if (v > max) {
      r.set_invalid();
      return 0;
    }
    return static_cast<std::uint32_t>(v);
  }
};

/**
 * @brief The text area of a frame as the up-to-two contiguous pieces it occupies in the ring.
 *
 * The three strings are concatenated; use the lengths in @ref log_ring_header to split them. Valid only while
 * the reader still holds the sink's lock (the callback of `read_one`).
 */
struct RELOCO_POINTER log_ring_text {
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

/** @brief What a write just did to the ring; passed to the sync hook (see @ref log_ring_sync). */
struct RELOCO_POINTER log_ring_sync_info {
  /** @brief The ring after the write (e.g. to publish `size()` or the free space). */
  const reloco::detail::unowned_ring_base<char> &ring;
  /** @brief Sequence number of the frame just written. */
  std::uint32_t seq{};
  /** @brief Size in ring bytes of the frame just written. */
  std::size_t frame_bytes{};
  /** @brief True if the ring was empty before this write (the "became non-empty" edge). */
  bool was_empty{};
  /** @brief Older frames this write evicted (no-wait records on a full ring). */
  std::size_t evicted_messages{};
  /** @brief Ring bytes freed by those evictions. */
  std::size_t evicted_bytes{};
};

/**
 * @brief Single callback a @ref log_ring_sink calls after **each** stored record, to mirror the ring state to
 * something outside it (update byte counters in shared memory, kick a VM with an IPI, ...).
 *
 * It runs once per record, with the sink's lock held, so what it publishes is consistent with the ring. It
 * must be short, non-blocking, IRQ-safe if records come from IRQs, and must not log or take the sink's lock.
 */
class RELOCO_POINTER log_ring_sync {
public:
  using callback = void (*)(void *ctx, const log_ring_sync_info &info) noexcept;

  constexpr log_ring_sync() noexcept = default;
  constexpr log_ring_sync(reloco::value_ptr<void> ctx RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS,
                          callback cb) noexcept
      : ctx_(ctx), cb_(cb) {}

  void operator()(const log_ring_sync_info &info) const noexcept {
    if (cb_ != nullptr) {
      cb_(ctx_.get(), info);
    }
  }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return cb_ != nullptr; }

private:
  reloco::value_ptr<void> ctx_{};
  callback cb_{nullptr};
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
template <typename Lock> class RELOCO_POINTER log_ring_sink {
public:
  using lock_type = Lock;
  using ring_type = reloco::detail::unowned_ring_base<char>;

  /** @brief Worst-case ring bytes taken by the packed header and the written tag of a frame. */
  static constexpr std::size_t max_frame_overhead = log_ring_header_codec::max_header_size + log_ring_written_tag_size;

  /** @param ring External ring storage; must outlive the sink. */
  explicit log_ring_sink(ring_type &ring RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept : ring_(ring) {}

  log_ring_sink(const log_ring_sink &) = delete;
  log_ring_sink &operator=(const log_ring_sink &) = delete;

  /** @brief The lock protecting the ring; readers take it while pumping messages. */
  [[nodiscard]] Lock &lock() & noexcept RELOCO_LIFETIMEBOUND { return lock_; }

  /** @brief The underlying ring, for readers. Touch it only while holding @ref lock. */
  [[nodiscard]] ring_type &ring() & noexcept RELOCO_LIFETIMEBOUND { return ring_; }

  /** @brief Counters. Call with @ref lock held. */
  [[nodiscard]] const log_ring_stats &stats() const & noexcept RELOCO_LIFETIMEBOUND { return stats_; }
  const log_ring_stats &stats() const && = delete; // would dangle: the temporary sink dies first

  /**
   * @brief Exact number of ring bytes the frame for @p msg would occupy right now (after any truncation needed
   * to fit the ring; the packed header size depends on the next sequence number), or 0 if it can never fit.
   * Takes the lock itself.
   */
  [[nodiscard]] std::size_t space_needed(const microfmt::log::extended_log_msg &msg) const & noexcept {
    guard g(lock_);
    const plan p = make_plan(msg, next_seq_);
    return p.ok ? p.frame_size : 0;
  }

  /**
   * @brief Whether storing @p msg would need to wait (can-wait) or overwrite (no-wait): the free space is
   * smaller than @ref space_needed. Takes the lock itself.
   */
  [[nodiscard]] bool full_impl(const microfmt::log::extended_log_msg &msg) const & noexcept {
    guard g(lock_);
    const plan p = make_plan(msg, next_seq_);
    if (!p.ok) {
      return false; // can never fit: waiting would not help, log_impl drops it
    }
    return ring_.free_space() < p.frame_size;
  }

  /** @brief Stores @p msg. Takes the lock itself; see the file comment for the full-ring policy. */
  void log_impl(const microfmt::log::extended_log_msg &msg) const & noexcept {
    guard g(lock_);
    const plan p = make_plan(msg, next_seq_);
    if (!p.ok) {
      ++stats_.dropped;
      return;
    }
    if (p.truncated) {
      ++stats_.truncated;
    }

    const reloco::array<reloco::span<const char>, 4> parts{
        {reloco::span<const char>(log_ring_written_tag.data(), log_ring_written_tag.size()),
         reloco::span<const char>(msg.logger_name.data(), p.header.name_len),
         reloco::span<const char>(p.file.data(), p.header.file_len),
         reloco::span<const char>(msg.payload.data(), p.header.message_len)}};

    const bool was_empty = ring_.empty();
    const std::uint64_t evicted_messages_before = stats_.overwritten_messages;
    const std::uint64_t evicted_bytes_before = stats_.overwritten_bytes;
    if (ring_.free_space() < p.frame_size) {
      if (msg.meta.can_wait()) {
        ++stats_.dropped;
        return;
      }
      evict_for(p.frame_size);
    }
    // Space is guaranteed now, so the "evicting" writer never has to evict (and never shreds a frame).
    if (ring_.template try_write_packed_frame_evicting<log_ring_header_codec>(p.header, parts).has_value()) {
      ++next_seq_;
      ++stats_.written;
      if (sync_) {
        sync_(log_ring_sync_info{ring_, p.header.seq, p.frame_size, was_empty,
                                 static_cast<std::size_t>(stats_.overwritten_messages - evicted_messages_before),
                                 static_cast<std::size_t>(stats_.overwritten_bytes - evicted_bytes_before)});
      }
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
    auto res = ring_.template try_consume_packed_frame<log_ring_header_codec>(
        [this, &fn](const log_ring_header &h, reloco::span<const char> c1, reloco::span<const char> c2) {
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

  /**
   * @brief Installs the per-write sync hook (see @ref log_ring_sync); an empty one removes it. Call it before
   * records flow, or with @ref lock held.
   */
  void set_sync(log_ring_sync hook RELOCO_LIFETIME_CAPTURE_BY_THIS) & noexcept { sync_ = std::move(hook); }

  /** @brief Registers the callback used by @ref notify_space (e.g. `fanout_log_sink::notifier()`). */
  void set_space_notifier(microfmt::log::space_notifier n) & noexcept { notifier_ = n; }

  /**
   * @brief Tells waiting writers that space was freed. Call it **without** @ref lock held: a fan-out takes its
   * own channel lock before calling `full()`/`log()` (which take this sink's lock), so notifying under the
   * sink's lock would invert the order.
   */
  void notify_space() const & noexcept { notifier_.notify(); }

private:
  struct RELOCO_POINTER guard {
    explicit guard(Lock &l RELOCO_LIFETIMEBOUND) noexcept : l_(l) { l_.lock(); }
    ~guard() noexcept { l_.unlock(); }
    guard(const guard &) = delete;
    guard &operator=(const guard &) = delete;
    Lock &l_;
  };

  struct RELOCO_POINTER plan {
    bool ok{false};
    bool truncated{false};
    microfmt::string_view file{};
    log_ring_header header{};
    std::size_t frame_size{0};
  };

  // Builds the header for @p msg with sequence number @p seq, clipping name, file and message (in that
  // priority) so the frame fits the ring, and computes the exact packed frame size.
  [[nodiscard]] plan make_plan(const microfmt::log::extended_log_msg &msg, std::uint32_t seq) const & noexcept {
    plan p;
    const std::size_t cap = std::min<std::size_t>(ring_.capacity(), 0xFFFFFFFFU);
    if (cap < max_frame_overhead) {
      return p;
    }
    p.file = msg.loc.has_value() ? microfmt::string_view(msg.loc.value().file) : microfmt::string_view{};
    std::size_t budget = cap - max_frame_overhead;
    const std::size_t want_name = msg.logger_name.size();
    const std::size_t want_file = p.file.size();
    const std::size_t want_msg = msg.payload.size();

    log_ring_header &h = p.header;
    h.name_len = static_cast<std::uint16_t>(std::min<std::size_t>({want_name, budget, 0xFFFFU}));
    budget -= h.name_len;
    h.file_len = static_cast<std::uint16_t>(std::min<std::size_t>({want_file, budget, 0xFFFFU}));
    budget -= h.file_len;
    h.message_len = static_cast<std::uint32_t>(std::min<std::size_t>({want_msg, budget, 0xFFFFFFFFU}));
    h.seq = seq;
    // The wire format keeps a column field; microfmt no longer records columns, so it is 0.
    h.line = msg.loc.has_value() ? static_cast<std::uint32_t>(msg.loc.value().line) : 0U;
    h.column = 0;
    h.time = msg.time;
    h.meta = msg.meta;
    h.lvl = static_cast<std::uint8_t>(msg.lvl);

    p.truncated = h.name_len != want_name || h.file_len != want_file || h.message_len != want_msg;

    reloco::array<char, log_ring_header_codec::max_header_size> scratch{};
    reloco::packed_writer w{reloco::span<char>(scratch)};
    log_ring_header_codec::encode(h, w);
    p.frame_size = log_ring_header_codec::frame_size(h, w.size());
    p.ok = w.ok();
    return p;
  }

  // Drops whole oldest frames, counting each, until 'needed' bytes are free.
  void evict_for(std::size_t needed) const & noexcept {
    while (ring_.free_space() < needed) {
      log_ring_header oldest{};
      std::size_t header_bytes = 0;
      std::size_t oldest_size = 0;
      if (ring_.template peek_packed_header<log_ring_header_codec>(oldest, header_bytes, oldest_size) !=
          ring_type::packed_probe::ok) {
        // Unparseable head: resynchronise by dropping everything rather than leaving a shredded frame.
        stats_.overwritten_bytes += ring_.size();
        ++stats_.corrupt;
        ring_.clear();
        return;
      }
      ring_.consume(oldest_size);
      ++stats_.overwritten_messages;
      stats_.overwritten_bytes += oldest_size;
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
  mutable Lock lock_{};
  RELOCO_UNSAFE("guarded by lock_: only code holding it reads or writes the counters") mutable log_ring_stats stats_ {};
  RELOCO_UNSAFE("guarded by lock_: only code holding it reads or advances the sequence")
  mutable std::uint32_t next_seq_ {
    0
  };
  microfmt::log::space_notifier notifier_{};
  log_ring_sync sync_{};
};

} // namespace structo

namespace microfmt::log {

/** @brief Plugs @ref structo::log_ring_sink into `extended_log_sink` / `fanout_log_sink`. */
template <typename Lock> struct extended_log_sink_traits<structo::log_ring_sink_tag<Lock>> {
  using context_type = structo::log_ring_sink<Lock>;
  static void log(const context_type &c, const extended_log_msg &m) noexcept { c.log_impl(m); }
  static bool full(const context_type &c, const extended_log_msg &m) noexcept { return c.full_impl(m); }
};

} // namespace microfmt::log
