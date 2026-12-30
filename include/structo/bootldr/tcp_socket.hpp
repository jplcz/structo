// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file tcp_socket.hpp
 * @brief TCP on a `bootldr::netstack`: `tcp_connect`, `tcp_listener` and `tcp_stream`. C++20 only.
 *
 * A `tcp_stream` is a stream as `reloco/io/stream.hpp` (include it) describes them, so everything reloco has for
 * streams works on it: reading by lines, copying, TLS, HTTP on both sides, WebSocket, MQTT.
 *
 * @code
 * reloco::local_task<void> hello(const structo::bootldr::netstack<1500> &net) {
 *   auto s = co_await co_await structo::bootldr::tcp_connect(net, {10, 0, 2, 2}, 7);
 *   co_await co_await reloco::io::async_write(net.io(), s, request);
 *   const std::size_t n = co_await co_await reloco::io::async_read_some(net.io(), s, buffer);
 * }                                                     // s goes: the connection ends in the background
 *
 * reloco::local_task<void> serve(const structo::bootldr::netstack<1500> &net) {
 *   structo::bootldr::tcp_listener listener(net);
 *   co_await listener.listen(80);
 *   for (;;) {
 *     auto s = co_await co_await listener.accept();
 *     (void)reloco::io::spawn(net.io(), session(net.io(), std::move(s)));
 *   }
 * }
 * @endcode
 *
 * Streams and listeners borrow the stack, which outlives them. A stream must not be moved, closed or destroyed while an
 * operation runs on it. Everything runs on the reactor's thread.
 */

#include "../net/tcp_connection.hpp"
#include "udp_socket.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/cell.hpp>
#include <reloco/io/async_channel.hpp>
#include <reloco/io/detail/post_operation.hpp>
#include <reloco/optional.hpp>
#include <reloco/pin_list.hpp>
#include <reloco/rc.hpp>
#include <reloco/siphash.hpp>
#include <reloco/vector.hpp>

namespace structo::bootldr {

/** @brief How a stack does TCP. */
struct tcp_options {
  /** Its `mss` is limited to what the stack's MTU allows; left at its default, it is that. */
  net::tcp_config protocol{};
  std::size_t receive_buffer = 8192; ///< Per connection, from the stack's allocator.
  std::size_t send_buffer = 8192;
  std::size_t max_connections = 32; ///< Including those that only wait for their end.
  /** Makes first sequence numbers hard to guess for others: random, and different on every start. */
  reloco::siphash_key secret{};
};

class tcp_demux;
class tcp_stream;
class tcp_listener;

namespace detail {

/** @brief A connection of a stack, shared by the stack and the stream. */
class tcp_shared {
public:
  using engine = net::basic_tcp_connection<reloco::vector<std::uint8_t>>;

  tcp_shared(const reactor &r RELOCO_LIFETIMEBOUND, const reactor::event &kick RELOCO_LIFETIMEBOUND,
             reloco::vector<std::uint8_t> rx, reloco::vector<std::uint8_t> tx, const net::tcp_config &cfg) noexcept
      : engine_(engine(std::move(rx), std::move(tx), cfg)), changed_(r), kick_(kick) {}
  tcp_shared(const tcp_shared &) = delete;
  tcp_shared &operator=(const tcp_shared &) = delete;

  /** @brief Does something to the connection, tells the stack to look after it, and wakes whoever waits. */
  template <typename F> auto with(F &&f) const noexcept {
    kick_.set();
    return quietly(std::forward<F>(f));
  }
  /** @brief The same without telling the stack: it is the stack that calls. */
  template <typename F> auto quietly(F &&f) const noexcept {
    const auto e = engine_.borrow_mut();
    if constexpr (std::is_void_v<decltype(f(*e))>) {
      f(*e);
      wake(*e);
    } else {
      auto r = f(*e);
      wake(*e);
      return r;
    }
  }
  template <typename F> auto look(F &&f) const noexcept {
    const auto e = engine_.borrow();
    return f(*e);
  }

  /** @brief What a read finds: bytes, the end (0), an error, or `try_again`. */
  [[nodiscard]] reloco::result<std::size_t> take(reloco::span<std::byte> out) const noexcept {
    return quietly([this, out](engine &e) noexcept -> reloco::result<std::size_t> {
      if (const std::size_t n = e.read(out.cast_to<std::uint8_t>()); n != 0) {
        kick_.set();
        return n;
      }
      if (e.at_end())
        return std::size_t{0};
      if (const auto why = e.failure())
        return reloco::unexpected(*why);
      if (e.state() == net::tcp_state::closed)
        return std::size_t{0};
      return reloco::unexpected(reloco::error::try_again);
    });
  }
  [[nodiscard]] reloco::result<std::size_t> put(reloco::span<const std::byte> data) const noexcept {
    return quietly([this, data](engine &e) noexcept -> reloco::result<std::size_t> {
      if (const std::size_t n = e.write(data.cast_to<const std::uint8_t>()); n != 0) {
        kick_.set();
        return n;
      }
      if (const auto why = e.failure())
        return reloco::unexpected(*why);
      if (e.state() != net::tcp_state::established && e.state() != net::tcp_state::close_wait)
        return reloco::unexpected(reloco::error::broken_pipe);
      return reloco::unexpected(reloco::error::try_again);
    });
  }

  /** @brief One attempt of an operation, which waits in @p queue if it has to. */
  [[nodiscard]] static reloco::optional<reloco::result<std::size_t>>
  settle(const reloco::ref_cell<reloco::io::detail::channel_queue> &queue, reloco::io::detail::channel_waiter *self,
         const reloco::result<std::size_t> &r) noexcept {
    const bool wait = !r && r.error() == reloco::error::try_again;
    if (self != nullptr) {
      const auto q = queue.borrow_mut();
      RELOCO_UNSAFE("self is the operation's own waiter, which leaves the queue before it dies") {
        wait ? q->join(*self) : q->leave(*self);
      }
    }
    return wait ? reloco::nullopt : reloco::optional<reloco::result<std::size_t>>(r);
  }

  reloco::ref_cell<engine> engine_;
  reloco::ref_cell<reloco::io::detail::channel_queue> readers_{};
  reloco::ref_cell<reloco::io::detail::channel_queue> writers_{};
  reactor::event changed_;             ///< For `tcp_connect`.
  reloco::cell<bool> pending_{false};  ///< From a listener, and not accepted yet.
  reloco::cell<bool> released_{false}; ///< No stream has it any more.

private:
  void wake(const engine &e) const noexcept {
    const bool over = e.state() == net::tcp_state::closed;
    if (e.readable() != 0 || e.at_end() || over) {
      const auto q = readers_.borrow();
      q->wake_first();
    }
    if (e.writable() != 0 || over) {
      const auto q = writers_.borrow();
      q->wake_first();
    }
    if (e.opened() || over)
      changed_.set();
  }

  const reactor::event &kick_;
};

class RELOCO_POINTER tcp_read_step {
public:
  using value_type = std::size_t;
  tcp_read_step(const tcp_shared &from RELOCO_LIFETIMEBOUND, reloco::span<std::byte> buf RELOCO_LIFETIMEBOUND) noexcept
      : from_(&from), buf_(buf) {}
  [[nodiscard]] reloco::optional<reloco::result<value_type>>
  attempt(reloco::io::detail::channel_waiter *self) noexcept {
    RELOCO_UNSAFE("from_ is the connection of the stream the operation was started on, which outlives it") {
      return tcp_shared::settle(from_->readers_, self, from_->take(buf_));
    }
  }
  void leave(reloco::io::detail::channel_waiter &self) noexcept {
    RELOCO_UNSAFE("from_ is the connection of the stream the operation was started on, which outlives it") {
      const auto q = from_->readers_.borrow_mut();
      q->leave(self);
    }
  }

private:
  reloco::value_ptr<const tcp_shared> from_;
  reloco::span<std::byte> buf_;
};

class RELOCO_POINTER tcp_write_step {
public:
  using value_type = std::size_t;
  tcp_write_step(const tcp_shared &to RELOCO_LIFETIMEBOUND,
                 reloco::span<const std::byte> data RELOCO_LIFETIMEBOUND) noexcept
      : to_(&to), data_(data) {}
  [[nodiscard]] reloco::optional<reloco::result<value_type>>
  attempt(reloco::io::detail::channel_waiter *self) noexcept {
    RELOCO_UNSAFE("to_ is the connection of the stream the operation was started on, which outlives it") {
      return tcp_shared::settle(to_->writers_, self, to_->put(data_));
    }
  }
  void leave(reloco::io::detail::channel_waiter &self) noexcept {
    RELOCO_UNSAFE("to_ is the connection of the stream the operation was started on, which outlives it") {
      const auto q = to_->writers_.borrow_mut();
      q->leave(self);
    }
  }

private:
  reloco::value_ptr<const tcp_shared> to_;
  reloco::span<const std::byte> data_;
};

} // namespace detail

/** @brief An open connection: a stream (`reloco/io/stream.hpp`). Destroying it ends the connection in the background:
 * the other side gets what was written and then the end, or a reset if this side left data unread. */
class RELOCO_OWNER tcp_stream {
public:
  using reactor_type = reactor;
  using read_operation = reloco::io::channel_operation<reactor, detail::tcp_read_step>;
  using write_operation = reloco::io::channel_operation<reactor, detail::tcp_write_step>;
  using finish_operation = reloco::io::detail::post_operation<reactor>;
  using cancel_ref = reloco::optional<const reactor::cancel_signal &>;

  tcp_stream(tcp_stream &&o) noexcept : io_(o.io_), shared_(std::move(o.shared_)) {}
  tcp_stream &operator=(tcp_stream &&o) noexcept {
    if (this != &o) {
      close();
      io_ = o.io_;
      shared_ = std::move(o.shared_);
    }
    return *this;
  }
  tcp_stream(const tcp_stream &) = delete;
  tcp_stream &operator=(const tcp_stream &) = delete;
  ~tcp_stream() { close(); }

  template <typename Handler>
  void start_read(read_operation &op, reloco::span<std::byte> buf RELOCO_LIFETIME_CAPTURE_BY(op), Handler &&handler,
                  cancel_ref cancel) const noexcept RELOCO_LIFETIME_CAPTURE_BY(op) {
    op.start({*shared_, buf}, std::forward<Handler>(handler), cancel ? &*cancel : nullptr);
  }
  template <typename Handler>
  void start_write(write_operation &op, reloco::span<const std::byte> data RELOCO_LIFETIME_CAPTURE_BY(op),
                   Handler &&handler, cancel_ref cancel) const noexcept RELOCO_LIFETIME_CAPTURE_BY(op) {
    op.start({*shared_, data}, std::forward<Handler>(handler), cancel ? &*cancel : nullptr);
  }
  template <typename Handler> void start_finish(finish_operation &op, Handler &&handler, cancel_ref) const noexcept {
    op.start(shared_->with([](detail::tcp_shared::engine &e) noexcept -> reloco::result<void> {
      if (const auto why = e.failure())
        return reloco::unexpected(*why);
      e.finish();
      return {};
    }),
             std::forward<Handler>(handler));
  }

  /** @brief Ends the connection, as the destructor does. The stream is good for nothing after that. */
  void close() noexcept {
    if (!shared_)
      return;
    const std::uint64_t now = now_ms(*io_);
    shared_->released_.set(true);
    shared_->with([now](detail::tcp_shared::engine &e) noexcept { e.release(now); });
    shared_ = {};
  }
  /** @brief Breaks the connection off: the other side gets a reset, and operations here fail. */
  void abort() const noexcept {
    shared_->with([](detail::tcp_shared::engine &e) noexcept { e.abort(); });
  }

  /** @brief The addresses and ports. */
  [[nodiscard]] net::tcp_endpoints endpoints() const noexcept {
    return shared_->look([](const detail::tcp_shared::engine &e) noexcept { return e.endpoints(); });
  }
  [[nodiscard]] net::tcp_state state() const noexcept {
    return shared_->look([](const detail::tcp_shared::engine &e) noexcept { return e.state(); });
  }

private:
  friend class tcp_demux;
  friend class tcp_listener;
  tcp_stream(const reactor &r RELOCO_LIFETIMEBOUND, reloco::rc<const detail::tcp_shared> shared) noexcept
      : io_(r), shared_(std::move(shared)) {}

  reloco::optional<const reactor &> io_;
  reloco::rc<const detail::tcp_shared> shared_;
};

/** @brief Takes the connections that others open to one port. */
class RELOCO_POINTER tcp_listener {
public:
  explicit tcp_listener(const tcp_demux &stack RELOCO_LIFETIMEBOUND) noexcept;
  tcp_listener(const tcp_listener &) = delete;
  tcp_listener &operator=(const tcp_listener &) = delete;
  ~tcp_listener() { close(); }

  /** @brief Starts to take connections. At most @p backlog wait to be accepted or to finish opening; what comes on top
   * is not answered, so that the other side tries again. `invalid_state` if already listening, `address_in_use` if
   * another listener has the port. */
  [[nodiscard]] inline reloco::result<void> listen(std::uint16_t port, std::size_t backlog = 4) noexcept;
  /** @brief Stops; connections that were not accepted are reset. `accept` fails with `operation_canceled`. */
  inline void close() noexcept;
  /** @brief Waits for the next open connection. One caller at a time. */
  [[nodiscard]] inline reloco::local_task<tcp_stream> accept() const noexcept;
  /** @brief The same without waiting: `try_again` if there is none. */
  [[nodiscard]] inline reloco::result<tcp_stream> try_accept() const noexcept;

  [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

private:
  friend class tcp_demux;
  reloco::pin_list_hook link_;
  const tcp_demux &stack_;
  reactor::event ready_;
  std::uint16_t port_ = 0; ///< 0: not listening.
  std::size_t backlog_ = 0;
};

/** @brief The TCP part of a stack: `netstack<Mtu>` derives from it, and connections and listeners plug into it. */
class tcp_demux : public udp_demux {
public:
  tcp_demux(const reactor &r RELOCO_LIFETIMEBOUND, reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND,
            const tcp_options &options, std::size_t mtu) noexcept
      : udp_demux(r, alloc), options_(options), mtu_(mtu), connections_(list(alloc)), kick_(r) {
    const std::size_t largest = mtu - net::ipv4_header_size - net::tcp_header_size;
    if (options_.protocol.mss == default_mss || options_.protocol.mss > largest)
      options_.protocol.mss = static_cast<std::uint16_t>(largest < 0xFFFF ? largest : 0xFFFF);
  }

  /** @brief Gives @p pkt to its connection or listener; what belongs to none is answered with a reset. False if it is
   * no TCP segment. */
  bool deliver_tcp(const net::ip_packet &pkt) const noexcept {
    if (pkt.protocol != net::ip_proto_tcp)
      return false;
    const auto s = net::parse_tcp(pkt.payload, pkt.src, pkt.dst);
    if (!s || !has_address(pkt.dst))
      return false;
    const net::tcp_endpoints at{pkt.dst, pkt.src, s->dst_port, s->src_port};
    const std::uint64_t now = now_ms(io());
    for (std::size_t i = 0;; ++i) {
      const auto c = at_index(i);
      if (!c)
        break;
      const bool mine =
          c->look([&](const engine &e) noexcept { return e.state() != net::tcp_state::closed && e.endpoints() == at; });
      if (!mine)
        continue;
      const bool opened = c->with([&](engine &e) noexcept {
        const bool before = e.opened();
        e.receive(*s, now);
        return !before && e.opened();
      });
      if (opened && c->pending_.get())
        tell_listener(at.local_port);
      return true;
    }
    if (!s->has(net::tcp_flag::rst) &&
        !(s->has(net::tcp_flag::syn) && !s->has(net::tcp_flag::ack) && admit(at, *s, now)))
      refuse(at, *s);
    return true;
  }

  /** @brief A router says that packets of the connection @p at larger than @p mtu do not get through, and quotes the
   * one with sequence number @p seq. */
  void path_mtu(const net::tcp_endpoints &at, std::uint32_t mtu, std::uint32_t seq) const noexcept {
    const std::uint64_t now = now_ms(io());
    for (std::size_t i = 0;; ++i) {
      const auto c = at_index(i);
      if (!c)
        return;
      if (c->look([&](const engine &e) noexcept { return e.endpoints() == at; }))
        c->with([&](engine &e) noexcept { e.path_mtu(mtu, seq, now); });
    }
  }

  /** @brief Connections there are, including those that only wait for their end. */
  [[nodiscard]] std::size_t connection_count() const noexcept {
    const auto all = connections_.borrow();
    return all->size();
  }

  /** @brief Opens a connection. Errors: `invalid_state` (the stack has no address yet), `connection_refused`,
   * `timed_out`, `capacity_exceeded`, `allocation_failed`. Dropping the task gives the attempt up. */
  [[nodiscard]] reloco::local_task<tcp_stream> connect(net::ip_address to, std::uint16_t port) const noexcept {
    const net::ip_address from = local_address(to);
    if (from.is_unspecified())
      co_await reloco::unexpected(reloco::error::invalid_state);
    const std::uint16_t local = pick_tcp_port();
    if (local == 0)
      co_await reloco::unexpected(reloco::error::address_in_use);
    const net::tcp_endpoints at{from, to, local, port};
    tcp_stream s(io(), co_await add());
    const std::uint64_t now = now_ms(io());
    s.shared_->with([&](engine &e) noexcept { e.connect(at, first_sequence(at, now), now); });
    for (;;) {
      s.shared_->changed_.reset();
      const auto done = s.shared_->look([](const engine &e) noexcept -> reloco::result<bool> {
        if (const auto why = e.failure())
          return reloco::unexpected(*why);
        return e.opened();
      });
      if (!done)
        co_await reloco::unexpected(done.error());
      if (*done)
        co_return std::move(s);
      co_await co_await reloco::io::wait_event(io(), s.shared_->changed_);
    }
  }

protected:
  ~tcp_demux() = default;

  /** @brief The task that sends for all connections, one segment of each in turn. */
  static reloco::local_task<void> run_tcp(const tcp_demux &d) noexcept {
    reloco::vector<std::uint8_t> out(d.allocator());
    co_await out.try_resize(d.mtu_ - net::ipv4_header_size);
    const reloco::span<std::uint8_t> room(out);
    for (;;) {
      d.kick_.reset();
      bool sent = false;
      std::uint64_t next = ~std::uint64_t{0};
      if (const auto r = d.refusal_.replace(reloco::nullopt)) {
        if (const auto n = net::build_tcp(r->segment, 0, r->at.local, r->at.remote, room))
          (void)co_await d.send_ip_in_turn(net::ip_proto_tcp, r->at.local, r->at.remote, room.first(*n));
        sent = true;
      }
      for (std::size_t i = 0;; ++i) {
        const auto c = d.at_index(i);
        if (!c)
          break;
        const std::uint64_t now = now_ms(d.io());
        const std::size_t n = c->quietly([&](engine &e) noexcept {
          const std::size_t size = e.emit(now, room);
          e.shed();
          return size;
        });
        const auto [from, to, at] = c->look([](const engine &e) noexcept {
          return wakeup{e.endpoints().local, e.endpoints().remote, e.deadline().value_or(~std::uint64_t{0})};
        });
        next = at < next ? at : next;
        if (n != 0) {
          sent = true;
          (void)co_await d.send_ip_in_turn(net::ip_proto_tcp, from, to,
                                           room.first(n)); // lost like on any network if not
        }
      }
      d.sweep();
      if (sent) {
        co_await reloco::io::schedule(d.io());
        continue;
      }
      const std::uint64_t now = now_ms(d.io());
      if (next <= now)
        co_await reloco::io::schedule(d.io());
      else if (next == ~std::uint64_t{0})
        (void)co_await reloco::io::wait_event(d.io(), d.kick_);
      else
        (void)co_await reloco::io::with_timeout(
            d.io(), reloco::duration::from_millis(next - now),
            [&d](const auto &sig) noexcept { return reloco::io::wait_event(d.io(), d.kick_, sig); });
    }
  }

private:
  friend class tcp_listener;
  using engine = detail::tcp_shared::engine;
  using shared = reloco::rc<const detail::tcp_shared>;
  using list = reloco::vector<shared>;
  static constexpr std::uint16_t default_mss = net::tcp_config{}.mss;

  struct wakeup {
    net::ip_address from{};
    net::ip_address to{};
    std::uint64_t at = 0;
  };
  struct RELOCO_POINTER refusal {
    net::tcp_endpoints at{};
    net::tcp_segment segment{};
  };

  [[nodiscard]] shared at_index(std::size_t i) const noexcept {
    const auto all = connections_.borrow();
    return i < all->size() ? (*all)[i] : shared{};
  }

  /** A new connection, in the list. */
  [[nodiscard]] reloco::result<shared> add() const noexcept {
    sweep();
    if (connection_count() >= options_.max_connections)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    RELOCO_ASSIGN_OR_RETURN(auto rx,
                            reloco::vector<std::uint8_t>::try_allocate_sized(allocator(), options_.receive_buffer));
    RELOCO_ASSIGN_OR_RETURN(auto tx,
                            reloco::vector<std::uint8_t>::try_allocate_sized(allocator(), options_.send_buffer));
    RELOCO_ASSIGN_OR_RETURN(auto made, reloco::try_allocate_combined_rc<detail::tcp_shared>(
                                           allocator(), io(), kick_, std::move(rx), std::move(tx), options_.protocol));
    shared c(std::move(made));
    const auto all = connections_.borrow_mut();
    RELOCO_RETURN_IF_ERROR(all->try_push_back(c));
    return c;
  }
  /** Forgets the connections that are over and that nobody has. */
  void sweep() const noexcept {
    const auto all = connections_.borrow_mut();
    for (std::size_t i = 0; i < all->size();) {
      const shared &c = (*all)[i];
      const bool over = (c->released_.get() || c->pending_.get()) && c->look([](const engine &e) noexcept {
        return e.state() == net::tcp_state::closed && !e.has_reset();
      });
      if (over)
        (void)all->try_erase_at(i);
      else
        ++i;
    }
  }

  [[nodiscard]] std::uint32_t first_sequence(const net::tcp_endpoints &at, std::uint64_t now) const noexcept {
    reloco::siphash13_hasher h(options_.secret);
    for (const std::uint8_t b : at.local.octets())
      h.write_u8(b);
    for (const std::uint8_t b : at.remote.octets())
      h.write_u8(b);
    h.write_u16(at.local_port);
    h.write_u16(at.remote_port);
    return static_cast<std::uint32_t>(h.finish()) + static_cast<std::uint32_t>(now * 250);
  }

  [[nodiscard]] bool listening(std::uint16_t port) const noexcept {
    bool found = false;
    listeners_.for_each([&](const tcp_listener &l) noexcept { found = found || l.port_ == port; });
    return found;
  }
  [[nodiscard]] bool tcp_port_in_use(std::uint16_t port) const noexcept {
    const auto all = connections_.borrow();
    for (const shared &c : *all)
      if (c->look([port](const engine &e) noexcept { return e.endpoints().local_port == port; }))
        return true;
    return listening(port);
  }
  [[nodiscard]] std::uint16_t pick_tcp_port() const noexcept {
    for (std::uint32_t i = 0; i < 16384; ++i) {
      const std::uint16_t p = next_tcp_port_.get();
      next_tcp_port_.set(p == 65535 ? std::uint16_t{49152} : static_cast<std::uint16_t>(p + 1));
      if (!tcp_port_in_use(p))
        return p;
    }
    return 0;
  }

  /** A SYN for a listener; false if there is none. */
  [[nodiscard]] RELOCO_NOINLINE bool admit(const net::tcp_endpoints &at, const net::tcp_segment &s,
                                           std::uint64_t now) const noexcept {
    bool found = false;
    std::size_t backlog = 0;
    listeners_.for_each([&](const tcp_listener &l) noexcept {
      if (l.port_ == at.local_port) {
        found = true;
        backlog = l.backlog_;
      }
    });
    if (!found || waiting(at.local_port) >= backlog)
      return found;
    if (const auto c = add()) { // no memory: the other side tries again
      (*c)->pending_.set(true);
      (*c)->with([&](engine &e) noexcept { e.accept(at, s, first_sequence(at, now), now); });
    }
    return true;
  }
  /** Connections of a listener that were not accepted yet. */
  [[nodiscard]] std::size_t waiting(std::uint16_t port) const noexcept {
    std::size_t n = 0;
    const auto all = connections_.borrow();
    for (const shared &c : *all)
      n += c->pending_.get() && c->look([port](const engine &e) noexcept {
        return e.endpoints().local_port == port && e.state() != net::tcp_state::closed;
      })
               ? std::size_t{1}
               : std::size_t{0};
    return n;
  }
  void tell_listener(std::uint16_t port) const noexcept {
    listeners_.for_each([port](const tcp_listener &l) noexcept {
      if (l.port_ == port)
        l.ready_.set();
    });
  }
  RELOCO_NOINLINE void refuse(const net::tcp_endpoints &at, const net::tcp_segment &s) const noexcept {
    refusal r;
    r.at = at;
    r.segment.src_port = at.local_port;
    r.segment.dst_port = at.remote_port;
    if (s.has(net::tcp_flag::ack)) {
      r.segment.flags = net::tcp_flag::rst;
      r.segment.seq = s.ack;
    } else {
      r.segment.flags = net::tcp_flag::rst | net::tcp_flag::ack;
      r.segment.ack = s.seq + s.length();
    }
    refusal_.set(r); // one at a time: under a flood of them, most are not answered
    kick_.set();
  }

  tcp_options options_;
  std::size_t mtu_;
  reloco::ref_cell<list> connections_;
  reloco::cell<reloco::optional<refusal>> refusal_{};
  reloco::cell<std::uint16_t> next_tcp_port_{49152};
  reactor::event kick_;
  reloco::pin_list<tcp_listener, &tcp_listener::link_> listeners_;
};

inline tcp_listener::tcp_listener(const tcp_demux &stack) noexcept : stack_(stack), ready_(stack.io()) {}

inline reloco::result<void> tcp_listener::listen(std::uint16_t port, std::size_t backlog) noexcept {
  if (port_ != 0)
    return reloco::unexpected(reloco::error::invalid_state);
  if (port == 0)
    return reloco::unexpected(reloco::error::invalid_argument);
  if (stack_.listening(port))
    return reloco::unexpected(reloco::error::address_in_use);
  port_ = port;
  backlog_ = backlog;
  stack_.listeners_.push_back(*this);
  return {};
}

inline void tcp_listener::close() noexcept {
  if (port_ == 0)
    return;
  const std::uint16_t port = port_;
  port_ = 0;
  stack_.listeners_.remove(*this);
  for (std::size_t i = 0;; ++i) {
    const auto c = stack_.at_index(i);
    if (!c)
      break;
    if (c->pending_.get() &&
        c->look([port](const tcp_demux::engine &e) noexcept { return e.endpoints().local_port == port; }))
      c->with([](tcp_demux::engine &e) noexcept { e.abort(); });
  }
  ready_.set();
}

inline reloco::result<tcp_stream> tcp_listener::try_accept() const noexcept {
  if (port_ == 0)
    return reloco::unexpected(reloco::error::operation_canceled);
  for (std::size_t i = 0;; ++i) {
    auto c = stack_.at_index(i);
    if (!c)
      return reloco::unexpected(reloco::error::try_again);
    const bool mine = c->pending_.get() && c->look([this](const tcp_demux::engine &e) noexcept {
      return e.opened() && e.state() != net::tcp_state::closed && e.endpoints().local_port == port_;
    });
    if (mine) {
      c->pending_.set(false);
      return tcp_stream(stack_.io(), std::move(c));
    }
  }
}

inline reloco::local_task<tcp_stream> tcp_listener::accept() const noexcept {
  for (;;) {
    ready_.reset();
    auto s = try_accept();
    if (s || s.error() != reloco::error::try_again)
      co_return co_await std::move(s);
    co_await co_await reloco::io::wait_event(stack_.io(), ready_);
  }
}

/** @brief Opens a connection to @p port of @p to: see `tcp_demux::connect`. */
[[nodiscard]] RELOCO_CORO_WRAPPER inline reloco::local_task<tcp_stream>
tcp_connect(const tcp_demux &stack RELOCO_LIFETIMEBOUND, net::ip_address to, std::uint16_t port) noexcept {
  return stack.connect(to, port);
}

} // namespace structo::bootldr

#endif // RELOCO_HAS_COROUTINES
