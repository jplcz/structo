// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file log_stream_sink.hpp
 * @brief Extended log sink that appends *caller-formatted* text to an external byte ring (a plain stream,
 * no frames).
 *
 * Unlike @ref structo::log_ring_sink, which stores typed records, this sink stores whatever the owner's
 * formatter writes. The owner supplies a **format policy** with two members:
 *
 * @code
 * struct my_format {
 *   // Exact (or upper-bound) number of bytes format() will append for 'msg'. Usually trivial, e.g. for
 *   // "<name>: <text>\n" it is name + 2 + text + 1. The sink reserves this much room *before* formatting
 *   // (evicting the oldest bytes for no-wait records), so format() never has to deal with a full ring.
 *   std::size_t size(const microfmt::log::extended_log_msg &msg) const noexcept {
 *     return msg.logger_name.size() + 2 + msg.payload.size() + 1;
 *   }
 *
 *   // Appends the text for 'msg' to 'out'. Anything beyond size() bytes is discarded.
 *   void format(const microfmt::log::extended_log_msg &msg, structo::log_stream_writer &out) const noexcept {
 *     out.append(msg.logger_name);
 *     out.append(": ");
 *     out.append(msg.payload);
 *     out.put('\n');
 *     // or, to use microfmt formatting directly: auto s = out.as_sink(); microfmt::format_to(s, "{}: {}\n", ...);
 *   }
 * };
 *
 * reloco::inline_ring_buffer<char, 4096> storage;
 * structo::log_stream_sink<reloco::spin_lock, my_format> sink(storage);
 *
 * microfmt::log::extended_log_sink s(structo::log_stream_sink_tag<reloco::spin_lock, my_format>{}, sink,
 *                                    microfmt::log::level::info);
 *
 * // Reader (e.g. pumping a virtual device): read through the guard, released at the end of the statement.
 * reloco::array<char, 64> buf{};
 * const std::size_t n = sink.lock()->read(reloco::span<char>(buf));
 * sink.notify_space();   // wake can-wait writers; WITHOUT the lock
 * @endcode
 *
 * Full-ring policy matches @ref structo::log_ring_sink: no-wait records evict the oldest *bytes* (counted in
 * `stats().overwritten_bytes`); can-wait records that find no room are dropped (the fan-out normally waited
 * for `full()` to turn false first). A record whose `size()` exceeds the ring capacity is dropped. The
 * optional sync hook (@ref structo::log_ring_sync) fires once per stored record under the lock; its
 * `seq` is the running record count (wrapping) and `frame_bytes` the bytes appended.
 */

#include "log_ring_sink.hpp"

#include <utility>

namespace structo {

/** @brief Append-only view of the stream handed to a format policy. Writes beyond the reserved size are cut. */
class RELOCO_POINTER log_stream_writer {
public:
  log_stream_writer(reloco::detail::unowned_ring_base<char> &ring RELOCO_LIFETIMEBOUND, std::size_t budget) noexcept
      : ring_(ring), budget_(budget) {}

  /** @brief Appends @p text; returns the bytes actually appended (less than requested only past the reservation). */
  std::size_t append_bytes(reloco::span<const char> text) & noexcept {
    const std::size_t n = std::min(text.size(), budget_ - used_);
    if (n != 0 && ring_.try_write(text.first(n)).has_value()) {
      used_ += n;
      return n;
    }
    return 0;
  }

  /** @brief Appends a string view (e.g. `msg.payload`, `msg.logger_name`). */
  std::size_t append(microfmt::string_view text) & noexcept {
    return append_bytes(reloco::span<const char>(text.data(), text.size()));
  }

  /** @brief Appends one character. */
  std::size_t put(char c) noexcept { return append_bytes(reloco::span<const char>(&c, 1)); }

  /**
   * @brief Adapter for microfmt formatting: the returned `microfmt::sink` appends into this writer (and is
   * cut at the reservation like every other write). The writer must outlive it.
   */
  [[nodiscard]] microfmt::sink as_sink() & noexcept RELOCO_LIFETIMEBOUND {
    return reloco::sink::to<&log_stream_writer::append>(*this);
  }

  /** @brief Bytes appended so far. */
  [[nodiscard]] std::size_t written() const noexcept { return used_; }

  /** @brief Bytes still allowed by the reservation. */
  [[nodiscard]] std::size_t remaining() const noexcept { return budget_ - used_; }

private:
  reloco::detail::unowned_ring_base<char> &ring_;
  std::size_t budget_{};
  std::size_t used_{0};
};

/** @brief Counters of a @ref log_stream_sink, read through its guard (`sink.lock()->stats()`). */
struct log_stream_stats {
  /** @brief Records appended. */
  std::uint64_t written{0};
  /** @brief Bytes appended. */
  std::uint64_t written_bytes{0};
  /** @brief Oldest bytes evicted to make room for no-wait records. */
  std::uint64_t overwritten_bytes{0};
  /** @brief Records not stored (can-wait with no room, or larger than the ring). */
  std::uint64_t dropped{0};
};

/** @brief Tag selecting the `extended_log_sink_traits` specialization of a @ref log_stream_sink. */
template <typename Lock, typename Format> struct log_stream_sink_tag {};

/**
 * @brief What a @ref log_stream_sink's lock guards (the `State` of Rust's `Mutex<L, State<'r>>`): the borrowed
 * ring and the counters. Reached only through the sink's guard (`sink.lock()`).
 */
class RELOCO_POINTER log_stream_state {
public:
  using ring_type = reloco::detail::unowned_ring_base<char>;

  explicit log_stream_state(ring_type &ring RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept
      : ring_(ring) {}

  /** @brief The ring, for readers that drain it some other way. */
  [[nodiscard]] ring_type &ring() & noexcept RELOCO_LIFETIMEBOUND { return ring_; }
  [[nodiscard]] const ring_type &ring() const & noexcept RELOCO_LIFETIMEBOUND { return ring_; }

  /** @brief The counters. */
  [[nodiscard]] const log_stream_stats &stats() const & noexcept RELOCO_LIFETIMEBOUND { return stats_; }

  /** @brief Reads and consumes up to `dest.size()` bytes. */
  std::size_t read(reloco::span<char> dest) & noexcept { return ring_.read(dest); }

private:
  template <typename Lock, typename Format> friend class log_stream_sink;

  [[nodiscard]] bool full(std::size_t need) const & noexcept {
    return need <= ring_.capacity() && ring_.free_space() < need;
  }

  template <typename Format>
  void store(const microfmt::log::extended_log_msg &msg, std::size_t need, const Format &format,
             const log_ring_sync &sync) & noexcept {
    if (need > ring_.capacity()) {
      ++stats_.dropped;
      return;
    }
    const bool was_empty = ring_.empty();
    std::size_t evicted = 0;
    if (ring_.free_space() < need) {
      if (msg.meta.can_wait()) {
        ++stats_.dropped;
        return;
      }
      evicted = need - ring_.free_space();
      ring_.consume(evicted);
      stats_.overwritten_bytes += evicted;
    }
    log_stream_writer out(ring_, need);
    format.format(msg, out);
    ++stats_.written;
    stats_.written_bytes += out.written();
    if (sync) {
      sync(log_ring_sync_info{ring_, static_cast<std::uint32_t>(stats_.written), out.written(), was_empty, 0, evicted});
    }
  }

  ring_type &ring_;
  log_stream_stats stats_{};
};

/**
 * @brief Extended log sink appending text produced by the owner's @p Format policy to an external byte ring.
 *
 * @tparam Lock   The lock of the sink's `reloco::guarded_mutex` (e.g. `reloco::spin_lock`), guarding the ring and the
 *         counters (@ref log_stream_state). Readers take it with @ref lock.
 * @tparam Format Default-constructible policy with `size_t size(const extended_log_msg &) const noexcept` and
 *         `void format(const extended_log_msg &, log_stream_writer &) const noexcept`; see the file comment.
 */
template <typename Lock, typename Format> class RELOCO_POINTER log_stream_sink {
public:
  using lock_type = Lock;
  using format_type = Format;
  using ring_type = log_stream_state::ring_type;
  using state_type = log_stream_state;
  /** @brief The guard @ref lock returns: Rust's `MutexGuard<State>`. */
  using guard = typename reloco::guarded_mutex<log_stream_state, Lock>::guard;

  /** @param ring External ring storage; must outlive the sink. */
  explicit log_stream_sink(ring_type &ring RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS,
                           Format format = Format{}) noexcept
      : state_(std::in_place, ring), format_(std::move(format)) {}

  log_stream_sink(const log_stream_sink &) = delete;
  log_stream_sink &operator=(const log_stream_sink &) = delete;

  /** @brief Locks the sink: the guard reaches the ring and the counters (`sink.lock()->read(buf)`). */
  [[nodiscard]] guard lock() const & noexcept RELOCO_LIFETIMEBOUND { return state_.lock(); }

  /** @brief Whether @p msg would need to wait (can-wait) or overwrite (no-wait). Takes the lock itself. */
  [[nodiscard]] bool full_impl(const microfmt::log::extended_log_msg &msg) const & noexcept {
    const std::size_t need = format_.size(msg);
    return state_.lock()->full(need);
  }

  /** @brief Formats and appends @p msg. Takes the lock itself; see the file comment for the policy. */
  void log_impl(const microfmt::log::extended_log_msg &msg) const & noexcept {
    const std::size_t need = format_.size(msg);
    state_.lock()->store(msg, need, format_, sync_);
  }

  /** @brief Installs the per-record sync hook (see @ref log_ring_sync); empty removes it. */
  void set_sync(log_ring_sync hook RELOCO_LIFETIME_CAPTURE_BY_THIS) & noexcept { sync_ = std::move(hook); }

  /** @brief Registers the callback used by @ref notify_space. */
  void set_space_notifier(microfmt::log::space_notifier n) & noexcept { notifier_ = n; }

  /** @brief Tells waiting writers space was freed. Call with no guard alive (lock order: see log_ring_sink). */
  void notify_space() const & noexcept { notifier_.notify(); }

private:
  reloco::guarded_mutex<log_stream_state, Lock> state_;
  Format format_;
  microfmt::log::space_notifier notifier_{};
  log_ring_sync sync_{};
};

} // namespace structo

namespace microfmt::log {

/** @brief Plugs @ref structo::log_stream_sink into `extended_log_sink` / `fanout_log_sink`. */
template <typename Lock, typename Format> struct extended_log_sink_traits<structo::log_stream_sink_tag<Lock, Format>> {
  using context_type = structo::log_stream_sink<Lock, Format>;
  static void log(const context_type &c, const extended_log_msg &m) noexcept { c.log_impl(m); }
  static bool full(const context_type &c, const extended_log_msg &m) noexcept { return c.full_impl(m); }
};

} // namespace microfmt::log
