// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file tcp_connection.hpp
 * @brief `structo::net::tcp_connection`: one TCP connection as a state machine without I/O (RFC 9293). It is given the
 * segments that arrive and the time, and says which segment to send next. `bootldr/tcp_socket.hpp` puts it on a network
 * stack; use this class to put it on another. C++20 only.
 *
 * @code
 * structo::net::tcp_connection c(rx_memory, tx_memory, config);
 * c.connect(endpoints, initial_sequence, now);
 * for (;;) {
 *   while (const std::size_t n = c.emit(now, out))        // everything that is to be sent now
 *     send_ip(out.first(n));
 *   wait_until(c.deadline(), or a segment comes, or the program reads or writes);
 *   if (segment) c.receive(*segment, now);
 * }
 * @endcode
 *
 * It has: window scaling, out-of-order data, delayed acknowledgements, retransmission by measured round-trip times
 * (RFC 6298), slow start, congestion avoidance and fast recovery (RFC 5681, 6582), probes of a closed window, and
 * answers to blind resets and SYNs instead of obedience (RFC 5961). It does not have selective acknowledgements,
 * timestamps or urgent data. Times are milliseconds of any steady clock.
 */

#include "tcp.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/array.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

#include <cstddef>
#include <cstdint>
#include <utility>

namespace structo::net {

struct tcp_config {
  std::uint16_t mss = 536;             ///< The largest payload to receive in a segment over IPv4: the MTU less 40.
  bool nodelay = true;                 ///< Send small pieces at once. False: collect them while data is on its way.
  std::uint8_t retries = 8;            ///< Of one segment, before the connection fails with `timed_out`.
  std::uint8_t connect_retries = 5;    ///< The same for the first segment.
  std::uint32_t min_rto_ms = 200;      ///< The shortest wait before a segment is sent again.
  std::uint32_t max_rto_ms = 60'000;   ///< The longest.
  std::uint32_t ack_delay_ms = 40;     ///< How long an acknowledgement waits for company.
  std::uint32_t time_wait_ms = 10'000; ///< How long the ports stay taken after the end.
  std::uint32_t linger_ms = 60'000;    ///< How long a closed connection waits for the other side to end, too.
  std::uint32_t keepalive_ms = 0;      ///< Ask the other side for a sign of life after so much silence. 0: never.
};

/** @brief Both ends of a connection. */
struct tcp_endpoints {
  ip_address local{};
  ip_address remote{};
  std::uint16_t local_port = 0;
  std::uint16_t remote_port = 0;
  [[nodiscard]] friend constexpr bool operator==(const tcp_endpoints &a, const tcp_endpoints &b) noexcept {
    return a.local_port == b.local_port && a.remote_port == b.remote_port && a.local == b.local && a.remote == b.remote;
  }
};

enum class tcp_state : std::uint8_t {
  closed,
  syn_sent,
  syn_received,
  established,
  fin_wait_1,
  fin_wait_2,
  close_wait,
  closing,
  last_ack,
  time_wait,
};

/** @brief A connection whose buffers are of type @p Buffer: a `span<std::uint8_t>` of memory it borrows, or something
 * that owns its memory, as `reloco::vector<std::uint8_t>`. */
template <typename Buffer = span<std::uint8_t>> class RELOCO_OWNER basic_tcp_connection {
public:
  /** @brief A closed connection. @p rx and @p tx keep data that the program has not read and that the other side has
   * not acknowledged; their sizes limit the speed: at least the bandwidth times the round-trip time is best. */
  basic_tcp_connection(Buffer rx RELOCO_LIFETIMEBOUND, Buffer tx RELOCO_LIFETIMEBOUND,
                       const tcp_config &cfg = {}) noexcept
      : cfg_(cfg), rx_(std::move(rx)), tx_(std::move(tx)) {
    while (rx_.size() >> shift_ > 0xFFFF && shift_ < 14)
      ++shift_;
  }

  /** @brief Starts to open a connection. @p iss is the first sequence number: hard to guess, and rising over time for
   * the same endpoints (RFC 6528). */
  void connect(const tcp_endpoints &e, std::uint32_t iss, std::uint64_t now) noexcept {
    begin(e, iss, now);
    state_ = tcp_state::syn_sent;
  }
  /** @brief Answers @p syn, a segment with SYN and without ACK or RST. */
  void accept(const tcp_endpoints &e, const tcp_segment &syn, std::uint32_t iss, std::uint64_t now) noexcept {
    begin(e, iss, now);
    take_syn(syn);
    state_ = tcp_state::syn_received;
  }

  [[nodiscard]] tcp_state state() const noexcept { return state_; }
  [[nodiscard]] const tcp_endpoints &endpoints() const noexcept RELOCO_LIFETIMEBOUND { return at_; }
  /** @brief The handshake is done, whatever has happened since. */
  [[nodiscard]] bool opened() const noexcept { return opened_; }
  /** @brief Why the connection broke: `connection_refused`, `connection_reset`, `timed_out`, or `connection_aborted`
   * after `abort()`. Nothing after an orderly end. */
  [[nodiscard]] reloco::optional<error> failure() const noexcept { return failure_; }

  // ---- the program's side ----

  /** @brief Room for data to send. 0 before the connection is open and after `finish()`. */
  [[nodiscard]] std::size_t writable() const noexcept {
    return !fin_ && (state_ == tcp_state::established || state_ == tcp_state::close_wait) ? tx_.size() - tx_size_ : 0;
  }
  /** @brief Takes as much of @p data as there is room for: the count. */
  std::size_t write(span<const std::uint8_t> data) noexcept {
    const std::size_t n = data.size() < writable() ? data.size() : writable();
    copy_in(tx_, wrap(tx_.size(), tx_at_ + tx_size_), data.first(n));
    tx_size_ += n;
    return n;
  }
  [[nodiscard]] std::size_t readable() const noexcept { return rx_size_; }
  /** @brief The other side has finished, and everything it sent has been read. */
  [[nodiscard]] bool at_end() const noexcept { return rx_size_ == 0 && fin_received_; }
  std::size_t read(span<std::uint8_t> out) noexcept {
    const std::size_t n = out.size() < rx_size_ ? out.size() : rx_size_;
    copy_out(rx_, rx_at_, out.first(n));
    rx_at_ = wrap(rx_.size(), rx_at_ + n);
    rx_size_ -= n;
    if (n != 0 && synchronized() && !fin_received_ && window_grew())
      ack_now_ = true; // the other side may be waiting for room
    return n;
  }

  /** @brief Nothing more will be written: the other side reads the end after what was. Reading goes on. */
  void finish() noexcept {
    fin_ = true;
    if (state_ == tcp_state::syn_sent)
      closed(reloco::nullopt);
    fin_moves();
  }
  /** @brief The program has no more use for the connection. Ends it in the background: orderly, or with a reset if data
   * was left unread. Drop the connection once it is `closed` and `emit` has nothing to send. */
  void release(std::uint64_t now) noexcept {
    released_ = true;
    if (rx_size_ != 0) {
      abort();
      return;
    }
    finish();
    if (state_ == tcp_state::fin_wait_2)
      end_at_ = now + cfg_.linger_ms;
  }
  /** @brief `emit` has a reset to send, also after the connection is closed. */
  [[nodiscard]] bool has_reset() const noexcept { return reset_.has_value(); }
  /** @brief Gives the buffers up, once nothing in them can matter any more: the program has released the connection,
   * and it only keeps the ports taken. */
  void shed() noexcept {
    if (released_ && state_ == tcp_state::time_wait && rx_.size() != 0) {
      rx_ = Buffer();
      tx_ = Buffer();
      rx_at_ = tx_at_ = 0;
    }
  }
  /** @brief Breaks the connection off: the other side gets a reset. */
  void abort() noexcept {
    if (state_ == tcp_state::closed || state_ == tcp_state::time_wait) {
      closed(failure_);
      return;
    }
    const bool tell = state_ != tcp_state::syn_sent;
    closed(error::connection_aborted);
    if (tell)
      reset_ = reset_reply{max_, true};
  }

  // ---- the network's side ----

  /** @brief A segment for these endpoints has arrived. */
  void receive(const tcp_segment &s, std::uint64_t now) noexcept {
    if (state_ == tcp_state::closed)
      return;
    if (state_ == tcp_state::syn_sent) {
      receive_in_syn_sent(s, now);
      return;
    }
    if (state_ == tcp_state::syn_received && s.has(tcp_flag::syn) && s.has(tcp_flag::ack) &&
        s.seq + 1 == rcv_next_) { // both sides opened at once: its SYN again, and with it the answer to ours
      tcp_segment answer = s;
      answer.flags &= static_cast<std::uint8_t>(~tcp_flag::syn);
      ++answer.seq;
      answer.window = static_cast<std::uint16_t>(s.window >> send_shift_);
      receive_synchronized(answer, now);
      return;
    }
    receive_synchronized(s, now);
  }

  /** @brief A router says that packets larger than @p mtu do not get through (ICMPv6 "packet too big"), and quotes one
   * that begins with sequence number @p seq. Segments are smaller from now on. */
  void path_mtu(std::uint32_t mtu, std::uint32_t seq, std::uint64_t now) noexcept {
    const std::uint32_t headers =
        static_cast<std::uint32_t>(at_.remote.is_ipv6() ? ipv6_header_size : ipv4_header_size) + tcp_header_size;
    const std::uint32_t least = at_.remote.is_ipv6() ? ipv6_min_mtu : 576;
    const std::uint32_t mss = (mtu < least ? least : mtu) - headers;
    // Only for what is on its way: others cannot know its numbers.
    if (!synchronized() || tcp_before(seq, una_) || !tcp_before(seq, max_) || mss >= segment_size())
      return;
    peer_mss_ = static_cast<std::uint16_t>(mss);
    timing_ = false;
    next_ = una_; // all of it again, in smaller pieces
    resend_at_ = now + rto();
  }

  /**
   * @brief The segment to send now, written to @p out with room for `mss` + 28 bytes: its size, or 0 if there is
   * nothing to send before `deadline()`. Call it again until then, and after every other call.
   */
  [[nodiscard]] std::size_t emit(std::uint64_t now, span<std::uint8_t> out) noexcept {
    if (reset_) {
      const reset_reply r = *reset_;
      reset_.reset();
      tcp_segment s = header(r.seq, static_cast<std::uint8_t>(tcp_flag::rst | (r.with_ack ? tcp_flag::ack : 0)));
      if (!r.with_ack)
        s.ack = 0;
      return build(s, 0, out);
    }
    run_timers(now);
    if (state_ == tcp_state::closed)
      return 0;
    if (state_ == tcp_state::syn_sent || state_ == tcp_state::syn_received)
      return next_ == iss_ ? emit_syn(now, out) : 0;
    if (const std::size_t n = emit_data(now, out); n != 0)
      return n;
    if (!ack_now_)
      return 0;
    const std::uint32_t seq = ack_seq();
    const tcp_segment s = header(seq, tcp_flag::ack);
    return build(s, 0, out);
  }

  /** @brief When to call `emit` again, if nothing happens before. */
  [[nodiscard]] reloco::optional<std::uint64_t> deadline() const noexcept {
    std::uint64_t at = never;
    for (const std::uint64_t t : {resend_at_, ack_at_, end_at_, keepalive_at()})
      at = t < at ? t : at;
    return at == never ? reloco::nullopt : reloco::optional<std::uint64_t>(at);
  }

private:
  static constexpr std::uint64_t never = ~std::uint64_t{0};

  struct range {
    std::uint32_t from = 0, to = 0;
  };
  struct reset_reply {
    std::uint32_t seq = 0;
    bool with_ack = false;
  };

  // ---- rings ----

  [[nodiscard]] static std::size_t wrap(std::size_t size, std::size_t i) noexcept { return i >= size ? i - size : i; }
  static void copy_in(span<std::uint8_t> ring, std::size_t at, span<const std::uint8_t> data) noexcept {
    const std::size_t head = data.size() < ring.size() - at ? data.size() : ring.size() - at;
    ring.subspan(at, head).copy_from(data.first(head));
    ring.first(data.size() - head).copy_from(data.subspan(head));
  }
  static void copy_out(span<const std::uint8_t> ring, std::size_t at, span<std::uint8_t> out) noexcept {
    const std::size_t head = out.size() < ring.size() - at ? out.size() : ring.size() - at;
    out.first(head).copy_from(ring.subspan(at, head));
    out.subspan(head).copy_from(ring.first(out.size() - head));
  }

  // ---- states ----

  void begin(const tcp_endpoints &e, std::uint32_t iss, std::uint64_t now) noexcept {
    at_ = e;
    iss_ = una_ = next_ = max_ = recover_ = iss;
    peer_mss_ = e.remote.is_ipv6() ? std::uint16_t{1220} : std::uint16_t{536};
    heard_at_ = now;
  }
  void closed(reloco::optional<error> why) noexcept {
    state_ = tcp_state::closed;
    failure_ = why;
    resend_at_ = ack_at_ = end_at_ = never;
    ack_now_ = false;
    ranges_ = 0;
  }
  [[nodiscard]] bool synchronized() const noexcept {
    return state_ != tcp_state::closed && state_ != tcp_state::syn_sent && state_ != tcp_state::syn_received;
  }
  [[nodiscard]] std::uint32_t fin_seq() const noexcept { // the number of our FIN
    return (una_ == iss_ ? iss_ + 1 : una_) + static_cast<std::uint32_t>(tx_size_);
  }
  /** Our FIN, wanted or acknowledged. */
  void fin_moves() noexcept {
    if (!fin_)
      return;
    if (state_ == tcp_state::established)
      state_ = tcp_state::fin_wait_1;
    else if (state_ == tcp_state::close_wait)
      state_ = tcp_state::last_ack;
  }
  void fin_acknowledged(std::uint64_t now) noexcept {
    switch (state_) {
    case tcp_state::fin_wait_1:
      state_ = tcp_state::fin_wait_2;
      if (released_)
        end_at_ = now + cfg_.linger_ms;
      break;
    case tcp_state::closing:
      state_ = tcp_state::time_wait;
      end_at_ = now + cfg_.time_wait_ms;
      break;
    case tcp_state::last_ack:
      closed(reloco::nullopt);
      break;
    default:
      break;
    }
  }

  void take_syn(const tcp_segment &s) noexcept {
    rcv_next_ = s.seq + 1;
    edge_ = rcv_next_;
    window_seq_ = s.seq;
    if (s.mss != 0)
      peer_mss_ = s.mss < 64 ? std::uint16_t{64} : s.mss;
    if (s.window_scale) {
      send_shift_ = *s.window_scale;
    } else {
      send_shift_ = 0;
      shift_ = 0; // both scale, or none
    }
    scaled_ = s.window_scale.has_value();
    send_window_ = s.window; // never scaled in a SYN
    const std::uint32_t m = segment_size();
    congestion_ = 4 * m < 4380 ? 4 * m : (2 * m > 4380 ? 2 * m : 4380);
  }

  void receive_in_syn_sent(const tcp_segment &s, std::uint64_t now) noexcept {
    const bool ours = s.has(tcp_flag::ack) && tcp_before(iss_, s.ack) && !tcp_before(max_, s.ack);
    if (s.has(tcp_flag::ack) && !ours) {
      if (!s.has(tcp_flag::rst))
        reset_ = reset_reply{s.ack, false};
      return;
    }
    if (s.has(tcp_flag::rst)) {
      if (ours)
        closed(error::connection_refused);
      return;
    }
    if (!s.has(tcp_flag::syn))
      return;
    take_syn(s);
    heard_at_ = now;
    if (!ours) { // both sides opened at once
      state_ = tcp_state::syn_received;
      next_ = iss_;
      return;
    }
    state_ = tcp_state::established;
    opened_ = true;
    window_ack_ = s.ack;
    ack_now_ = true;
    take_ack(s, now);
  }

  void receive_synchronized(const tcp_segment &s, std::uint64_t now) noexcept {
    if (!acceptable(s)) {
      if (!s.has(tcp_flag::rst)) {
        ack_now_ = true;
        if (state_ == tcp_state::syn_received && s.has(tcp_flag::syn))
          next_ = iss_; // it did not get our answer
        if (state_ == tcp_state::time_wait)
          end_at_ = now + cfg_.time_wait_ms;
      }
      return;
    }
    if (s.has(tcp_flag::rst)) {
      if (s.seq == rcv_next_)
        closed(state_ == tcp_state::time_wait ? reloco::optional<error>{} : error::connection_reset);
      else
        ack_now_ = true; // a real peer repeats it with the right number
      return;
    }
    if (s.has(tcp_flag::syn)) {
      ack_now_ = true;
      return;
    }
    if (!s.has(tcp_flag::ack))
      return;
    heard_at_ = now;
    keepalives_ = 0;
    if (state_ == tcp_state::syn_received) {
      if (!tcp_before(una_, s.ack) || tcp_before(max_, s.ack)) {
        reset_ = reset_reply{s.ack, false};
        return;
      }
      state_ = tcp_state::established;
      opened_ = true;
      send_window_ = std::uint32_t{s.window} << send_shift_;
      window_seq_ = s.seq;
      window_ack_ = s.ack;
    }
    if (tcp_before(max_, s.ack)) { // for something that was never sent
      ack_now_ = true;
      return;
    }
    take_ack(s, now);
    fin_moves();
    if (state_ == tcp_state::closed)
      return;
    take_data(s, now);
  }

  /** Whether some of the segment lies in the window, as far as there is room. */
  [[nodiscard]] bool acceptable(const tcp_segment &s) const noexcept {
    const std::uint32_t window = room();
    const std::uint32_t length = s.length();
    if (length == 0)
      return (s.seq - rcv_next_) <= window; // the number after the last of a full window, too
    return window != 0 &&
           ((s.seq - rcv_next_) < window || reloco::wrapping_add(s.seq - rcv_next_, length - 1) < window);
  }

  // ---- what we sent ----

  /** What we take in a segment: IPv6's header is longer. */
  [[nodiscard]] std::uint16_t own_mss() const noexcept {
    constexpr std::uint16_t more = ipv6_header_size - ipv4_header_size;
    return at_.remote.is_ipv6() && cfg_.mss > more ? static_cast<std::uint16_t>(cfg_.mss - more) : cfg_.mss;
  }
  [[nodiscard]] std::uint32_t segment_size() const noexcept { return peer_mss_ < own_mss() ? peer_mss_ : own_mss(); }
  [[nodiscard]] std::uint32_t in_flight() const noexcept { return next_ - una_; }

  void take_ack(const tcp_segment &s, std::uint64_t now) noexcept {
    const std::uint32_t window = s.has(tcp_flag::syn) ? s.window : std::uint32_t{s.window} << send_shift_;
    const std::uint32_t mss = segment_size();
    if (tcp_before(una_, s.ack)) {
      std::uint32_t n = s.ack - una_;
      const bool fin_too = fin_ && s.ack == fin_seq() + 1;
      if (una_ == iss_)
        --n; // the SYN
      if (fin_too)
        --n;
      tx_at_ = wrap(tx_.size(), tx_at_ + n);
      tx_size_ -= n;
      una_ = s.ack;
      if (tcp_before(next_, una_))
        next_ = una_;
      if (timing_ && tcp_before(timed_seq_, s.ack)) {
        timing_ = false;
        measured(now - timed_at_);
      }
      retries_ = 0;
      if (recovering_ && tcp_before(s.ack, recover_)) { // the next hole
        resend_first_ = true;
        congestion_ = congestion_ > reloco::saturating_sum(n, mss) ? congestion_ - n + mss : 2 * mss;
      } else if (recovering_) {
        recovering_ = false;
        congestion_ = threshold_;
      } else if (congestion_ < threshold_) {
        congestion_ += n < mss ? n : mss;
      } else {
        const std::uint32_t step = mss * mss / congestion_;
        congestion_ += step != 0 ? step : 1;
      }
      duplicates_ = 0;
      resend_at_ = una_ == max_ ? never : now + rto();
      if (fin_too)
        fin_acknowledged(now);
    } else if (s.ack == una_ && s.length() == 0 && max_ != una_ && window == send_window_ && window != 0) {
      if (duplicates_ < 255)
        ++duplicates_;
      if (duplicates_ == 3 && !recovering_ && tcp_before(recover_, s.ack + 1)) {
        slow_down();
        congestion_ = threshold_ + 3 * mss;
        recovering_ = true;
        recover_ = max_;
        resend_first_ = true;
      } else if (recovering_) {
        congestion_ += mss; // one more has left the network
      }
    } else if (window == 0) {
      retries_ = 0; // it is alive, and only slow
    }
    if (!s.has(tcp_flag::syn) &&
        (tcp_before(window_seq_, s.seq) || (window_seq_ == s.seq && !tcp_before(s.ack, window_ack_)))) {
      if (send_window_ == 0 && window != 0) {
        backoff_ = 0;
        if (probing_ || in_flight() == 0) { // a probe that found no room is sent again as part of what follows
          next_ = una_;
          resend_at_ = never;
        }
        probing_ = false;
      }
      send_window_ = window;
      window_seq_ = s.seq;
      window_ack_ = s.ack;
    }
  }

  void slow_down() noexcept {
    const std::uint32_t least = 2 * segment_size();
    threshold_ = (max_ - una_) / 2 > least ? (max_ - una_) / 2 : least;
  }
  void measured(std::uint64_t rtt) noexcept {
    const auto r = static_cast<std::uint32_t>(rtt < 60'000 ? rtt : 60'000);
    if (srtt8_ == 0) {
      srtt8_ = r * 8 + 1;
      var4_ = r * 2;
    } else {
      const std::uint32_t mean = srtt8_ / 8;
      const std::uint32_t off = mean > r ? mean - r : r - mean;
      var4_ = var4_ - var4_ / 4 + off;
      srtt8_ = srtt8_ - srtt8_ / 8 + r;
    }
    backoff_ = 0;
  }
  [[nodiscard]] std::uint64_t rto() const noexcept {
    std::uint64_t t = srtt8_ == 0 ? 1000 : std::uint64_t{srtt8_ / 8} + (var4_ != 0 ? var4_ : 1);
    t = t < cfg_.min_rto_ms ? cfg_.min_rto_ms : t;
    t <<= backoff_ < 16 ? backoff_ : 16;
    return t < cfg_.max_rto_ms ? t : cfg_.max_rto_ms;
  }

  [[nodiscard]] std::uint64_t keepalive_at() const noexcept {
    if (cfg_.keepalive_ms == 0 || !synchronized() || state_ == tcp_state::time_wait || max_ != una_)
      return never;
    return heard_at_ + cfg_.keepalive_ms + std::uint64_t{keepalives_} * (cfg_.keepalive_ms / 4 + 1);
  }

  void run_timers(std::uint64_t now) noexcept {
    if (now >= end_at_)
      closed(reloco::nullopt);
    if (now >= ack_at_)
      ack_now_ = true;
    if (now >= keepalive_at()) {
      if (keepalives_ == 5) {
        closed(error::timed_out);
        return;
      }
      ++keepalives_;
      probe_alive_ = true;
      ack_now_ = true;
    }
    if (now < resend_at_)
      return;
    resend_at_ = never;
    timing_ = false; // the answer would not tell which copy it is for
    if (synchronized() && send_window_ == 0) {
      probe_window_ = true;
      next_ = una_;
      if (retries_ != 0 && retries_ > cfg_.retries) {
        closed(error::timed_out);
        return;
      }
      ++retries_;
      ++backoff_;
      return;
    }
    if (retries_ >= (synchronized() ? cfg_.retries : cfg_.connect_retries)) {
      closed(error::timed_out);
      return;
    }
    ++retries_;
    ++backoff_;
    if (synchronized()) {
      slow_down();
      congestion_ = segment_size();
      recovering_ = false;
      resend_first_ = false;
      duplicates_ = 0;
      recover_ = max_; // no fast recovery for what is sent twice now
    }
    next_ = una_;
  }

  [[nodiscard]] std::size_t emit_syn(std::uint64_t now, span<std::uint8_t> out) noexcept {
    const bool reply = state_ == tcp_state::syn_received;
    tcp_segment s = header(iss_, static_cast<std::uint8_t>(tcp_flag::syn | (reply ? tcp_flag::ack : 0)));
    const std::uint32_t window = room();
    s.window = static_cast<std::uint16_t>(window < 0xFFFF ? window : 0xFFFF);
    s.mss = own_mss();
    if (!reply) {
      s.ack = 0;
      s.window_scale = shift_;
    } else if (scaled_) {
      s.window_scale = shift_;
    }
    edge_ = rcv_next_ + s.window;
    sent(iss_, 1, now);
    return build(s, 0, out);
  }

  [[nodiscard]] std::size_t emit_data(std::uint64_t now, span<std::uint8_t> out) noexcept {
    if (state_ == tcp_state::fin_wait_2 || state_ == tcp_state::time_wait)
      return 0;
    const std::size_t mss = segment_size();
    std::uint32_t seq = next_;
    std::size_t n = 0;
    if (resend_first_) {
      resend_first_ = false;
      seq = una_;
      n = tx_size_ < mss ? tx_size_ : mss;
    } else {
      if (fin_ && next_ == fin_seq() + 1)
        return 0; // all is sent
      const std::size_t left = tx_size_ - in_flight();
      const std::uint32_t window = send_window_ < congestion_ ? send_window_ : congestion_;
      const std::size_t allowed = window > in_flight() ? window - in_flight() : 0;
      n = left < mss ? left : mss;
      n = n < allowed ? n : allowed;
      if (probe_window_ && n == 0 && left != 0) {
        n = 1;
        probing_ = true;
      }
      probe_window_ = false;
      if (left != 0 && n == 0) {
        if (in_flight() == 0 && resend_at_ == never)
          resend_at_ = now + rto(); // look again: the news of a window may have been lost
        return 0;
      }
      if (n == 0 && !fin_)
        return 0;
      // Small pieces of what is there wait for the window to open, and all small ones do if so configured.
      if (n < mss && in_flight() != 0 && (n < left || (!cfg_.nodelay && !fin_)))
        return 0;
    }
    const std::size_t offset = seq - una_;
    const bool last = offset + n == tx_size_;
    const bool with_fin = fin_ && last;
    if (n == 0 && !with_fin)
      return 0;
    tcp_segment s = header(seq, static_cast<std::uint8_t>(tcp_flag::ack | (last && n != 0 ? tcp_flag::psh : 0) |
                                                          (with_fin ? tcp_flag::fin : 0)));
    if (out.size() < tcp_header_size + n)
      return 0;
    copy_out(tx_, wrap(tx_.size(), tx_at_ + offset), out.subspan(tcp_header_size, n));
    sent(seq, static_cast<std::uint32_t>(n) + (with_fin ? 1 : 0), now);
    return build(s, n, out);
  }

  /** Notes that numbers from @p seq on have been sent. */
  void sent(std::uint32_t seq, std::uint32_t length, std::uint64_t now) noexcept {
    const std::uint32_t end = seq + length;
    if (!timing_ && !tcp_before(seq, max_)) {
      timing_ = true;
      timed_seq_ = seq;
      timed_at_ = now;
    }
    if (tcp_before(next_, end))
      next_ = end;
    if (tcp_before(max_, end))
      max_ = end;
    if (resend_at_ == never)
      resend_at_ = now + rto();
  }

  // ---- what we receive ----

  [[nodiscard]] std::uint32_t room() const noexcept { return static_cast<std::uint32_t>(rx_.size() - rx_size_); }
  /** Whether the window can open far enough to be worth telling. */
  [[nodiscard]] bool window_grew() const noexcept {
    const std::uint32_t half = static_cast<std::uint32_t>(rx_.size() / 2);
    const std::uint32_t step = half < own_mss() ? half : own_mss();
    return static_cast<std::int32_t>(rcv_next_ + room() - edge_) >= static_cast<std::int32_t>(step);
  }

  void take_data(const tcp_segment &s, std::uint64_t now) noexcept {
    if (s.payload.empty() && !s.has(tcp_flag::fin))
      return;
    if (fin_received_ ||
        (state_ != tcp_state::established && state_ != tcp_state::fin_wait_1 && state_ != tcp_state::fin_wait_2)) {
      ack_now_ = true;
      return;
    }
    if (released_ && !s.payload.empty()) { // for nobody
      abort();
      return;
    }
    // The part between what has arrived and the end of the room.
    span<const std::uint8_t> data = s.payload;
    std::uint32_t seq = s.seq;
    bool fin = s.has(tcp_flag::fin);
    if (tcp_before(seq, rcv_next_)) {
      const std::uint32_t skip = rcv_next_ - seq;
      data = data.subspan(skip < data.size() ? skip : data.size());
      seq = rcv_next_;
    }
    const std::uint32_t offset = seq - rcv_next_;
    if (offset + data.size() > room()) {
      data = data.first(offset < room() ? room() - offset : 0);
      fin = false;
    }
    if (fin) {
      fin_known_ = true;
      peer_fin_ = seq + static_cast<std::uint32_t>(data.size());
    }
    const auto size = static_cast<std::uint32_t>(data.size());
    if (offset == 0 || (size != 0 && note_range(seq, seq + size)))
      copy_in(rx_, wrap(rx_.size(), wrap(rx_.size(), rx_at_ + rx_size_) + offset), data);
    if (offset == 0) {
      const bool holes = ranges_ != 0;
      advance(size);
      join_ranges();
      ++unanswered_;
      if (holes || unanswered_ >= 2 || cfg_.ack_delay_ms == 0)
        ack_now_ = true;
      else if (ack_at_ == never)
        ack_at_ = now + cfg_.ack_delay_ms;
    } else {
      ack_now_ = true; // tells the sender what is missing
    }
    if (fin_known_ && rcv_next_ == peer_fin_) {
      ++rcv_next_;
      fin_received_ = true;
      ack_now_ = true;
      if (state_ == tcp_state::established) {
        state_ = tcp_state::close_wait;
        fin_moves();
      } else if (state_ == tcp_state::fin_wait_1) {
        state_ = tcp_state::closing;
      } else {
        state_ = tcp_state::time_wait;
        end_at_ = now + cfg_.time_wait_ms;
      }
    }
  }

  void advance(std::uint32_t n) noexcept {
    rcv_next_ += n;
    rx_size_ += n;
  }
  /** Remembers data that came early; false if there are too many holes already. */
  [[nodiscard]] bool note_range(std::uint32_t from, std::uint32_t to) noexcept {
    std::size_t kept = 0;
    range all{from, to};
    for (std::size_t i = 0; i < ranges_; ++i) {
      const range r = early_[i];
      if (tcp_before(all.to, r.from) || tcp_before(r.to, all.from)) {
        early_[kept++] = r;
      } else {
        all.from = tcp_before(r.from, all.from) ? r.from : all.from;
        all.to = tcp_before(all.to, r.to) ? r.to : all.to;
      }
    }
    ranges_ = kept;
    if (kept == early_.size())
      return false;
    early_[ranges_++] = all;
    return true;
  }
  void join_ranges() noexcept {
    for (std::size_t i = 0; i < ranges_;) {
      const range r = early_[i];
      if (tcp_before(rcv_next_, r.from)) {
        ++i;
        continue;
      }
      if (tcp_before(rcv_next_, r.to))
        advance(r.to - rcv_next_);
      early_[i] = early_[--ranges_];
      i = 0; // one further back may now continue it
    }
  }

  // ---- segments ----

  /** For a segment without data. A number just before the window makes the other side answer. */
  [[nodiscard]] std::uint32_t ack_seq() noexcept {
    const bool ask = probe_alive_;
    probe_alive_ = false;
    return ask ? una_ - 1 : max_;
  }

  /** A header with the acknowledgement and the window as they are now; nothing else to say after it is sent. */
  [[nodiscard]] tcp_segment header(std::uint32_t seq, std::uint8_t flags) noexcept {
    tcp_segment s;
    s.src_port = at_.local_port;
    s.dst_port = at_.remote_port;
    s.seq = seq;
    s.ack = rcv_next_;
    s.flags = flags;
    std::uint32_t window = window_grew() ? room() : (tcp_before(rcv_next_, edge_) ? edge_ - rcv_next_ : 0);
    window >>= shift_;
    s.window = static_cast<std::uint16_t>(window < 0xFFFF ? window : 0xFFFF);
    if ((flags & tcp_flag::ack) != 0) {
      edge_ = rcv_next_ + (std::uint32_t{s.window} << shift_);
      ack_now_ = false;
      ack_at_ = never;
      unanswered_ = 0;
    }
    return s;
  }
  [[nodiscard]] std::size_t build(const tcp_segment &s, std::size_t payload, span<std::uint8_t> out) const noexcept {
    return build_tcp(s, payload, at_.local, at_.remote, out).value_or(0);
  }

  tcp_config cfg_;
  tcp_endpoints at_{};
  tcp_state state_ = tcp_state::closed;
  reloco::optional<error> failure_{};
  reloco::optional<reset_reply> reset_{};
  bool opened_ = false;
  bool released_ = false;

  // Sending: tx_ holds what follows una_, sent or not.
  Buffer rx_;
  Buffer tx_;
  std::size_t tx_at_ = 0;
  std::size_t tx_size_ = 0;
  std::uint32_t iss_ = 0;
  std::uint32_t una_ = 0;  ///< The first number not acknowledged.
  std::uint32_t next_ = 0; ///< The next to send.
  std::uint32_t max_ = 0;  ///< The first that was never sent; next_ goes back to repeat.
  std::uint32_t send_window_ = 0;
  std::uint32_t window_seq_ = 0; ///< Of the segment that told the window, to ignore older ones.
  std::uint32_t window_ack_ = 0;
  std::uint32_t congestion_ = 0;
  std::uint32_t threshold_ = 0x7FFF'FFFF;
  std::uint32_t recover_ = 0;
  std::uint32_t timed_seq_ = 0;
  std::uint64_t timed_at_ = 0;
  std::uint32_t srtt8_ = 0; ///< Smoothed round-trip time, times 8, and its variation, times 4.
  std::uint32_t var4_ = 0;
  std::uint16_t peer_mss_ = 536;
  std::uint8_t send_shift_ = 0;
  std::uint8_t backoff_ = 0;
  std::uint8_t retries_ = 0;
  std::uint8_t duplicates_ = 0;
  std::uint8_t keepalives_ = 0;
  bool fin_ = false;
  bool timing_ = false;
  bool recovering_ = false;
  bool resend_first_ = false;
  bool probe_window_ = false;
  bool probing_ = false;
  bool probe_alive_ = false;

  // Receiving: rx_ holds what was not read, and early data behind it.
  std::size_t rx_at_ = 0;
  std::size_t rx_size_ = 0;
  std::uint32_t rcv_next_ = 0;
  std::uint32_t edge_ = 0; ///< The end of the window we told.
  std::uint32_t peer_fin_ = 0;
  reloco::array<range, 4> early_{};
  std::size_t ranges_ = 0;
  std::uint8_t shift_ = 0;
  std::uint8_t unanswered_ = 0; ///< Segments since our last acknowledgement.
  bool scaled_ = false;
  bool fin_known_ = false;
  bool fin_received_ = false;
  bool ack_now_ = false;

  std::uint64_t resend_at_ = never;
  std::uint64_t ack_at_ = never;
  std::uint64_t end_at_ = never;
  std::uint64_t heard_at_ = 0;
};

/** @brief A connection in memory that the caller provides. */
using tcp_connection = basic_tcp_connection<>;

} // namespace structo::net

#endif // RELOCO_HAS_COROUTINES
