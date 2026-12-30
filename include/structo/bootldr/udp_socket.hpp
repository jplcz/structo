// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file udp_socket.hpp
 * @brief `structo::bootldr::udp_socket`: a UDP socket that plugs into a
 * `bootldr::netstack`. C++20 only.
 *
 * The socket object is owned by the client (it can live on the stack, in a
 * struct ... anywhere), but all of its *data* lives on the heap: every
 * received datagram is copied into a `reloco::vector` allocated from the
 * socket's allocator (by default the stack's), and `send_to()` builds its
 * packet in a heap buffer too. Nothing is statically sized. Allocation
 * failures are reported (`error::allocation_failed`) or, on receive, the
 * datagram is dropped and counted in `dropped()`.
 *
 * Datagrams for a bound port are queued, at most `max_queue` of them; further
 * ones are dropped (oldest are kept, like a full kernel socket buffer).
 * `receive_from()` suspends the calling task (on the reactor) until a
 * datagram is available.
 *
 * Lifetime: close or destroy a socket only when no task is still waiting in
 * `receive_from()` (cancel or finish such tasks first). A socket borrows its
 * netstack (shared, as Rust's `&NetStack`: many sockets plug into one), so the
 * netstack outlives it; a socket unlinks itself as it goes (a pinned link).
 *
 * @code
 * structo::bootldr::udp_socket sock{net};   // `net` is a started bootldr::netstack<Mtu>; heap comes from its allocator
 * sock.bind(5000);                          // receive datagrams sent to our UDP port 5000 (0 = pick a free port)
 *
 * reloco::local_task<void> echo(structo::bootldr::udp_socket &s) {
 *   reloco::array<std::uint8_t, 512> buf;   // receive buffer; longer datagrams are truncated (flag in the result)
 *   for (;;) {
 *     // Inner co_await suspends until a datagram arrives; outer unwraps the result or ends the task on error.
 *     auto rx = co_await co_await s.receive_from(buf);
 *     // Reply to whoever sent it: destination address, destination port, payload view.
 *     co_await co_await s.send_to(rx.source, rx.source_port, {buf.data(), rx.size});
 *   }
 * }
 * @endcode
 */

#include "reactor.hpp"

#include "../net/ipv4.hpp"
#include "../net/udp.hpp"

#include <reloco/cell.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/pin_list.hpp>
#include <reloco/vec_deque.hpp>

#if RELOCO_HAS_COROUTINES

namespace structo::bootldr {

class udp_demux;

/** @brief Result of `udp_socket::receive_from()`. */
struct udp_received {
  std::size_t size = 0;          ///< Bytes copied into the caller's buffer.
  net::ip_address source{};      ///< Sender's address.
  std::uint16_t source_port = 0; ///< Sender's UDP port.
  bool truncated = false;        ///< The datagram was longer than the buffer; the rest was discarded.
};

class RELOCO_OWNER udp_socket {
public:
  /** @brief Creates an unbound socket on `stack` (a `netstack`); its heap memory comes from the stack's allocator. */
  explicit udp_socket(const udp_demux &stack RELOCO_LIFETIMEBOUND, std::size_t max_queue = 8) noexcept;
  /** @brief As above, with an explicit allocator for the receive queue and send buffers. */
  udp_socket(const udp_demux &stack RELOCO_LIFETIMEBOUND, reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND,
             std::size_t max_queue = 8) noexcept;
  udp_socket(const udp_socket &) = delete;
  udp_socket &operator=(const udp_socket &) = delete;
  ~udp_socket() { close(); }

  /**
   * @brief Starts receiving datagrams addressed to local `port` (0 = pick a free ephemeral port).
   * `error::invalid_state` if already bound, `error::busy` if the port is taken. Returns the bound port.
   */
  [[nodiscard]] inline reloco::result<std::uint16_t> bind(std::uint16_t port = 0) noexcept;

  /** @brief Unbinds, discards queued datagrams and wakes waiting receivers (they fail with
   * `error::operation_canceled`). */
  inline void close() noexcept;

  [[nodiscard]] bool is_bound() const noexcept { return bound_; }
  [[nodiscard]] std::uint16_t local_port() const noexcept { return port_.get(); }
  /** @brief Datagrams currently queued. */
  [[nodiscard]] std::size_t pending() const noexcept {
    const auto queue = queue_.borrow();
    return queue->size();
  }
  /** @brief Datagrams discarded because the queue was full or memory was short. */
  [[nodiscard]] std::uint32_t dropped() const noexcept { return dropped_.get(); }

  /** @brief Takes one queued datagram without waiting; `error::try_again` if there is none. */
  [[nodiscard]] inline reloco::result<udp_received> try_receive_from(reloco::span<std::uint8_t> buf) noexcept;

  /** @brief Awaits one datagram (see `try_receive_from`); `error::invalid_state` if the socket is not bound. */
  [[nodiscard]] inline reloco::local_task<udp_received> receive_from(reloco::span<std::uint8_t> buf) noexcept;

  /**
   * @brief Like `receive_from(buf)` but gives up with `error::timed_out` after `timeout_ms` milliseconds
   * (reactor clock). 0 only checks the queue.
   */
  [[nodiscard]] inline reloco::local_task<udp_received> receive_from(reloco::span<std::uint8_t> buf,
                                                                     std::uint64_t timeout_ms) noexcept;

  /**
   * @brief Sends one datagram. Binds an ephemeral port first if needed. Fails with `error::invalid_state` when
   * the stack has no address yet and `error::out_of_range` if it exceeds the IP MTU; waits while the link is busy.
   */
  [[nodiscard]] inline reloco::local_task<void> send_to(net::ip_address dst, std::uint16_t dst_port,
                                                        reloco::span<const std::uint8_t> data) noexcept;

private:
  friend class udp_demux;

  struct entry {
    net::ip_address source{};
    std::uint16_t port = 0;
    reloco::vector<std::uint8_t> data;
  };

  // Queues a datagram for this socket; always consumes it (a full queue counts as a drop). From the stack, which
  // reaches a bound socket through its list while the socket's owner may be using it: what it touches are cells.
  inline void enqueue(net::ip_address src, const net::udp_datagram &d) const noexcept;

  reloco::pin_list_hook link_;
  const udp_demux &stack_;
  reloco::allocator_ref alloc_;
  std::size_t max_queue_{};
  reloco::ref_cell<reloco::vec_deque<entry>> queue_;
  reactor::event ready_;
  reloco::cell<std::uint16_t> port_{0};
  bool bound_ = false;
  reloco::cell<std::uint32_t> dropped_{0};
};

/**
 * @brief The non-template part of a network stack that sockets plug into; `netstack<Mtu>` derives from it.
 * Holds the bound sockets, demultiplexes received UDP datagrams to them and sends their datagrams. Shared
 * (Rust's `&self` with cells inside): every socket on it borrows it at once.
 */
class udp_demux {
public:
  udp_demux(const reactor &r RELOCO_LIFETIMEBOUND, reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND) noexcept
      : io_(r), alloc_(alloc) {}
  udp_demux(const udp_demux &) = delete;
  udp_demux &operator=(const udp_demux &) = delete;

  /** @brief The reactor the stack and its sockets run on: what the stack borrows, not the stack. */
  [[nodiscard]] const reactor &io() const noexcept { return io_; }
  /** @brief The heap of the sockets' queues and send buffers: what the stack borrows, not the stack. */
  [[nodiscard]] reloco::allocator_ref allocator() const noexcept { return alloc_; }

  /** @brief Delivers `pkt` to the socket bound to its destination port. False if it is not UDP or nobody listens. */
  bool deliver_udp(const net::ip_packet &pkt) const noexcept {
    if (pkt.protocol != net::ip_proto_udp)
      return false;
    auto d = net::parse_udp(pkt.payload, pkt.src, pkt.dst);
    if (!d)
      return false;
    bool delivered = false;
    sockets_.for_each([&](const udp_socket &s) noexcept {
      if (!delivered && s.port_.get() == d->dst_port) {
        s.enqueue(pkt.src, *d);
        delivered = true;
      }
    });
    return delivered;
  }

protected:
  ~udp_demux() = default;

  /** @brief Transmits one packet from `src`, an address of ours, to `dst`, of the same family. */
  [[nodiscard]] virtual reloco::local_task<void> send_ip(std::uint8_t protocol, net::ip_address src,
                                                         net::ip_address dst,
                                                         reloco::span<const std::uint8_t> payload) const noexcept = 0;
  /** @brief The same, but waits while another sender is in flight. */
  [[nodiscard]] reloco::local_task<void> send_ip_in_turn(std::uint8_t protocol, net::ip_address src,
                                                         net::ip_address dst,
                                                         reloco::span<const std::uint8_t> payload) const noexcept {
    for (;;) {
      auto sent = co_await send_ip(protocol, src, dst, payload);
      if (sent)
        co_return;
      if (sent.error() != reloco::error::busy)
        co_await reloco::unexpected(sent.error());
      co_await reloco::io::schedule(io_);
    }
  }
  /** @brief Our address to talk to @p dst from; unspecified while there is none. */
  [[nodiscard]] virtual net::ip_address local_address(const net::ip_address &dst) const noexcept = 0;
  /** @brief @p a is an address of ours, and no group. */
  [[nodiscard]] virtual bool has_address(const net::ip_address &a) const noexcept = 0;

private:
  friend class udp_socket;

  [[nodiscard]] bool port_in_use(std::uint16_t port) const noexcept {
    bool used = false;
    sockets_.for_each([&](const udp_socket &s) noexcept { used = used || s.port_.get() == port; });
    return used;
  }

  [[nodiscard]] std::uint16_t pick_port() const noexcept {
    for (std::uint32_t i = 0; i < 16384; ++i) {
      const std::uint16_t p = next_port_.get();
      next_port_.set(p == 65535 ? std::uint16_t{49152} : static_cast<std::uint16_t>(p + 1));
      if (!port_in_use(p))
        return p;
    }
    return 0;
  }

  const reactor &io_;
  reloco::allocator_ref alloc_;
  reloco::cell<std::uint16_t> next_port_{49152};
  reloco::pin_list<udp_socket, &udp_socket::link_> sockets_;
};

inline udp_socket::udp_socket(const udp_demux &stack, std::size_t max_queue) noexcept
    : udp_socket(stack, stack.allocator(), max_queue) {}

inline udp_socket::udp_socket(const udp_demux &stack, reloco::allocator_ref alloc, std::size_t max_queue) noexcept
    : stack_(stack), alloc_(alloc), max_queue_(max_queue), queue_(reloco::vec_deque<entry>(alloc)), ready_(stack.io()) {
}

inline reloco::result<std::uint16_t> udp_socket::bind(std::uint16_t port) noexcept {
  if (bound_)
    return reloco::unexpected(reloco::error::invalid_state);
  if (port == 0)
    port = stack_.pick_port();
  if (port == 0 || stack_.port_in_use(port))
    return reloco::unexpected(reloco::error::busy);
  port_.set(port);
  bound_ = true;
  stack_.sockets_.push_back(*this);
  return port;
}

inline void udp_socket::close() noexcept {
  if (!bound_)
    return;
  bound_ = false;
  stack_.sockets_.remove(*this);
  {
    auto queue = queue_.borrow_mut();
    queue->clear();
  }
  ready_.set(); // receivers wake, see bound_ == false and fail
}

inline void udp_socket::enqueue(net::ip_address src, const net::udp_datagram &d) const noexcept {
  auto queue = queue_.borrow_mut();
  if (queue->size() >= max_queue_) {
    dropped_.set(dropped_.get() + 1);
    return;
  }
  entry e;
  e.source = src;
  e.port = d.src_port;
  e.data = reloco::vector<std::uint8_t>(alloc_);
  if (!e.data.try_append(d.payload) || !queue->try_push_back(std::move(e))) {
    dropped_.set(dropped_.get() + 1);
    return;
  }
  ready_.set();
}

inline reloco::result<udp_received> udp_socket::try_receive_from(reloco::span<std::uint8_t> buf) noexcept {
  if (!bound_)
    return reloco::unexpected(reloco::error::invalid_state);
  auto queue = queue_.borrow_mut();
  if (queue->empty())
    return reloco::unexpected(reloco::error::try_again);
  udp_received out;
  {
    const entry &e = (*queue)[0];
    out.source = e.source;
    out.source_port = e.port;
    out.size = e.data.size() < buf.size() ? e.data.size() : buf.size();
    out.truncated = e.data.size() > buf.size();
    buf.first(out.size).copy_from(reloco::span<const std::uint8_t>(e.data).first(out.size));
  }
  (void)queue->try_pop_front();
  return out;
}

inline reloco::local_task<udp_received> udp_socket::receive_from(reloco::span<std::uint8_t> buf) noexcept {
  for (;;) {
    if (!bound_)
      co_await reloco::unexpected(reloco::error::operation_canceled);
    auto r = try_receive_from(buf);
    if (r)
      co_return *r;
    if (r.error() != reloco::error::try_again)
      co_await reloco::unexpected(r.error());
    ready_.reset();
    auto w = co_await reloco::io::wait_event(stack_.io(), ready_); // woken by enqueue() or close(); loop re-checks
    co_await std::move(w);
  }
}

inline reloco::local_task<udp_received> udp_socket::receive_from(reloco::span<std::uint8_t> buf,
                                                                 std::uint64_t timeout_ms) noexcept {
  const reactor &io = stack_.io();
  const std::uint64_t deadline = reloco::saturating_sum(now_ms(io), timeout_ms);
  for (;;) {
    if (!bound_)
      co_await reloco::unexpected(reloco::error::operation_canceled);
    auto r = try_receive_from(buf);
    if (r)
      co_return *r;
    if (r.error() != reloco::error::try_again)
      co_await reloco::unexpected(r.error());
    const std::uint64_t now = now_ms(io);
    if (now >= deadline)
      co_await reloco::unexpected(reloco::error::timed_out);
    ready_.reset();
    auto w = co_await reloco::io::with_timeout(
        io, reloco::duration::from_millis(deadline - now),
        [this, &io](const auto &sig) noexcept { return reloco::io::wait_event(io, ready_, sig); });
    if (!w && w.error() != reloco::error::timed_out)
      co_await reloco::unexpected(w.error());
    // set (a datagram or close) or timed out: the loop re-checks the queue first, so a datagram that
    // arrived at the deadline is not lost
  }
}

inline reloco::local_task<void> udp_socket::send_to(net::ip_address dst, std::uint16_t dst_port,
                                                    reloco::span<const std::uint8_t> data) noexcept {
  if (!bound_) {
    auto b = bind(0);
    if (!b)
      co_await reloco::unexpected(b.error());
  }
  const net::ip_address src = stack_.local_address(dst);
  if (src.is_unspecified())
    co_await reloco::unexpected(reloco::error::invalid_state);

  reloco::vector<std::uint8_t> pkt(alloc_);
  if (!pkt.try_resize(net::udp_header_size + data.size()))
    co_await reloco::unexpected(reloco::error::allocation_failed);
  auto n = net::build_udp(port_.get(), dst_port, data, src, dst, reloco::span<std::uint8_t>(pkt));
  if (!n)
    co_await reloco::unexpected(n.error());

  co_await co_await stack_.send_ip_in_turn(net::ip_proto_udp, src, dst,
                                           reloco::span<const std::uint8_t>(pkt).first(n.value()));
}

} // namespace structo::bootldr

#endif // RELOCO_HAS_COROUTINES
