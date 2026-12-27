// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// TCP sockets: two network stacks on one reactor, with a wire between them that can lose packets.

#include <gtest/gtest.h>

#include "bootldr_test_reactor.hpp"
#include "net_test_support.hpp"
#include "test_cell.hpp"

#include <structo/bootldr/netstack.hpp>

#include <reloco/array.hpp>
#include <reloco/io/http_server.hpp>
#include <reloco/io/stream.hpp>
#include <reloco/vec_deque.hpp>

#if RELOCO_HAS_COROUTINES

using namespace structo;
using namespace structo::net;
using net_test::bytes;
using net_test::make_bytes;

namespace {

constexpr std::size_t mtu = 1006;
constexpr ipv4_address left_ip{10, 0, 0, 1};
constexpr ipv4_address right_ip{10, 0, 0, 2};

using stack = bootldr::netstack<mtu>;
using frames = reloco::ref_cell<reloco::vec_deque<bytes>>;

/** One end of a cable without headers of its own, as a polled device. */
class RELOCO_POINTER cable_end {
public:
  cable_end(const frames &in RELOCO_LIFETIMEBOUND, const frames &out RELOCO_LIFETIMEBOUND,
            const reloco::cell<unsigned> &lose RELOCO_LIFETIMEBOUND) noexcept
      : in_(in), out_(out), lose_(lose) {}
  std::size_t mtu() const noexcept { return ::mtu; }
  reloco::result<bool> link_up() noexcept { return true; }
  reloco::result<void> try_send(reloco::span<const std::uint8_t> frame) noexcept {
    ++sent_;
    if (lose_.get() != 0 && sent_ % lose_.get() == 0)
      return {};
    const auto q = out_.borrow_mut();
    return q->try_push_back(make_bytes(frame));
  }
  reloco::result<std::size_t> try_receive(reloco::span<std::uint8_t> dst) noexcept {
    const auto q = in_.borrow_mut();
    if (q->empty())
      return reloco::unexpected(reloco::error::try_again);
    const std::size_t n = (*q)[0].size();
    dst.first(n).copy_from(net_test::as_span((*q)[0]));
    (void)q->try_pop_front();
    return n;
  }

private:
  const frames &in_;
  const frames &out_;
  const reloco::cell<unsigned> &lose_;
  unsigned sent_ = 0;
};

bootldr::netstack_config config(ipv4_address ip, std::uint64_t secret) {
  bootldr::netstack_config c;
  c.static_ip.address = ip;
  c.static_ip.netmask = ipv4_address{255, 255, 255, 0};
  c.tcp.secret = reloco::siphash_key{secret, secret * 3};
  c.tcp.max_connections = 6;
  c.tcp.protocol.time_wait_ms = 1000;
  return c;
}

class TcpSocket : public ::testing::Test {
protected:
  test_cell<bootldr_test::loop> io;
  const bootldr::reactor &r = io->r;
  frames to_left{}, to_right{};
  reloco::cell<unsigned> lose{0};
  cable_end left_end{to_left, to_right, lose};
  cable_end right_end{to_right, to_left, lose};
  hw::polled_net_device<cable_end> left_nic{left_end};
  hw::polled_net_device<cable_end> right_nic{right_end};
  test_cell<stack> left{r, hw::net_device_ref{left_nic}, config(left_ip, 11)};
  test_cell<stack> right{r, hw::net_device_ref{right_nic}, config(right_ip, 22)};
  test_cell<bootldr::task_handle<>> tasks0{r}, tasks1{r}, tasks2{r}, tasks3{r}, tasks4{r}, tasks5{r}, tasks6{r};

  void SetUp() override {
    ASSERT_TRUE(left->start().has_value());
    ASSERT_TRUE(right->start().has_value());
  }
  /** Runs @p t until the test ends, at most. */
  void start(reloco::local_task<void> t) const {
    const auto &free = !tasks0->running()   ? tasks0
                       : !tasks1->running() ? tasks1
                       : !tasks2->running() ? tasks2
                       : !tasks3->running() ? tasks3
                       : !tasks4->running() ? tasks4
                       : !tasks5->running() ? tasks5
                                            : tasks6;
    ASSERT_TRUE(free->spawn(std::move(t)).has_value());
  }
  /** Runs until @p done, for up to @p ms. */
  template <typename F> bool run_until(F &&done, std::uint64_t ms = 20'000) const {
    for (std::uint64_t t = 0; t < ms; t += 5) {
      if (done())
        return true;
      io->step(5, 8);
    }
    return done();
  }
};

using text = reloco::string_view;
using buffer = reloco::array<std::byte, 256>;

/** What a task leaves behind. */
struct outcome {
  bool done = false;
  reloco::optional<reloco::error> why{};
  std::size_t bytes_seen = 0;
};
reloco::local_task<void> note(reloco::local_task<void> t, const test_cell<outcome> &o) {
  const auto r = co_await std::move(t);
  if (!r)
    o->why = r.error();
  o->done = true;
}

reloco::local_task<void> echo_session(const bootldr::reactor &io, bootldr::tcp_stream s) {
  buffer buf{};
  for (;;) {
    const std::size_t n = co_await co_await reloco::io::async_read_some(io, s, buf.as_span());
    if (n == 0)
      break;
    co_await co_await reloco::io::async_write(io, s, reloco::span<const std::byte>(buf.as_span().first(n)));
  }
}
reloco::local_task<void> echo_server(const stack &net, std::uint16_t port, int sessions) {
  bootldr::tcp_listener l(net);
  co_await l.listen(port);
  for (int i = 0; i < sessions; ++i) {
    auto s = co_await co_await l.accept();
    co_await co_await echo_session(net.io(), std::move(s));
  }
}

/** Sends @p total bytes, a piece at a time, and expects them back. */
reloco::local_task<void> echo_client(const stack &net, std::uint16_t port, std::size_t total,
                                     const test_cell<outcome> &o) {
  auto s = co_await co_await bootldr::tcp_connect(net, right_ip, port);
  buffer buf{};
  for (std::size_t at = 0; at < total;) {
    const std::size_t n = total - at < buf.size() ? total - at : buf.size();
    for (std::size_t i = 0; i < n; ++i)
      buf[i] = static_cast<std::byte>((at + i) * 7 + (at >> 8));
    co_await co_await reloco::io::async_write(net.io(), s, reloco::span<const std::byte>(buf.as_span().first(n)));
    for (std::size_t got = 0; got < n;) {
      const std::size_t m = co_await co_await reloco::io::async_read_some(net.io(), s, buf.as_span().first(n - got));
      if (m == 0)
        co_await reloco::unexpected(reloco::error::broken_pipe);
      for (std::size_t i = 0; i < m; ++i)
        if (buf[i] != static_cast<std::byte>((at + got + i) * 7 + (at >> 8)))
          co_await reloco::unexpected(reloco::error::invalid_argument);
      got += m;
      o->bytes_seen += m;
    }
    at += n;
  }
}

} // namespace

TEST_F(TcpSocket, EchoAndOrderlyEnd) {
  const test_cell<outcome> server, client;
  start(note(echo_server(*right, 7, 1), server));
  start(note(echo_client(*left, 7, 5000, client), client));
  ASSERT_TRUE(run_until([&] { return server->done && client->done; }));
  EXPECT_FALSE(server->why.has_value());
  EXPECT_FALSE(client->why.has_value());
  EXPECT_EQ(client->bytes_seen, 5000u);
  // Both stacks forget the connection, one of them after the wait for stray segments.
  EXPECT_TRUE(run_until([&] { return left->connection_count() == 0 && right->connection_count() == 0; }, 3'000));
}

TEST_F(TcpSocket, EchoOverABadCable) {
  lose.set(7);
  const test_cell<outcome> server, client;
  start(note(echo_server(*right, 7, 1), server));
  start(note(echo_client(*left, 7, 20'000, client), client));
  ASSERT_TRUE(run_until([&] { return server->done && client->done; }, 200'000));
  EXPECT_FALSE(server->why.has_value());
  EXPECT_FALSE(client->why.has_value());
  EXPECT_EQ(client->bytes_seen, 20'000u);
}

TEST_F(TcpSocket, NobodyListens) {
  const test_cell<outcome> client;
  start(note(echo_client(*left, 9, 10, client), client));
  ASSERT_TRUE(run_until([&] { return client->done; }, 500));
  EXPECT_EQ(client->why.value_or(reloco::error::io_error), reloco::error::connection_refused);
  EXPECT_TRUE(run_until([&] { return left->connection_count() == 0; }, 500));
}

TEST_F(TcpSocket, NobodyThere) {
  lose.set(1);
  const test_cell<outcome> client;
  start(note(echo_client(*left, 9, 10, client), client));
  ASSERT_TRUE(run_until([&] { return client->done; }, 200'000));
  EXPECT_EQ(client->why.value_or(reloco::error::io_error), reloco::error::timed_out);
}

TEST_F(TcpSocket, BacklogAndClose) {
  bootldr::tcp_listener l(*right);
  EXPECT_EQ(l.try_accept().error(), reloco::error::operation_canceled);
  ASSERT_TRUE(l.listen(80, 2).has_value());
  EXPECT_EQ(l.listen(81).error(), reloco::error::invalid_state);
  {
    bootldr::tcp_listener other(*right);
    EXPECT_EQ(other.listen(80).error(), reloco::error::address_in_use);
  }
  const reloco::array<test_cell<outcome>, 3> c;
  for (const auto &o : c) {
    start(note(echo_client(*left, 80, 10, o), o));
    io->step(5, 8);
  }
  io->step(50, 20);
  EXPECT_EQ(right->connection_count(), 2u); // the third is not answered yet
  {
    auto first = l.try_accept();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->endpoints().local_port, 80);
    EXPECT_EQ(first->state(), tcp_state::established);
    EXPECT_TRUE(run_until([&] { return right->connection_count() == 3; }, 3'000)); // now it is
  } // reset: the client's bytes were not read
  l.close();
  EXPECT_TRUE(run_until([&] { return c[0]->done && c[1]->done && c[2]->done; }, 5'000));
  for (const auto &o : c)
    EXPECT_EQ(o->why.value_or(reloco::error::io_error), reloco::error::connection_reset);
  EXPECT_TRUE(run_until([&] { return right->connection_count() == 0; }, 500));
}

TEST_F(TcpSocket, TooManyConnections) {
  bootldr::tcp_listener l(*right);
  ASSERT_TRUE(l.listen(80, 20).has_value());
  const reloco::array<test_cell<outcome>, 7> c;
  for (const auto &o : c) {
    start(note(echo_client(*left, 80, 10, o), o));
  }
  io->step(5, 8);
  EXPECT_EQ(c[6]->why.value_or(reloco::error::io_error), reloco::error::capacity_exceeded);
  EXPECT_FALSE(c[5]->done);
}

TEST_F(TcpSocket, WaitingEndsWithTheListener) {
  bootldr::tcp_listener l(*right);
  ASSERT_TRUE(l.listen(80).has_value());
  const test_cell<outcome> o;
  const auto wait = [](const bootldr::tcp_listener &from) -> reloco::local_task<void> {
    auto s = co_await from.accept();
    co_await std::move(s);
  };
  RELOCO_UNSAFE("the task ends before l, which the test closes") { start(note(wait(test_pin(l)), o)); }
  io->step(5, 8);
  EXPECT_FALSE(o->done);
  l.close();
  io->step(5, 8);
  EXPECT_EQ(o->why.value_or(reloco::error::io_error), reloco::error::operation_canceled);
}

TEST_F(TcpSocket, HttpOverIt) {
  // reloco's HTTP server and client, without a socket of an operating system.
  using connection = reloco::io::http_server_connection<bootldr::tcp_stream>;
  const auto serve = [](const stack &net) -> reloco::local_task<void> {
    bootldr::tcp_listener l(net);
    co_await l.listen(80);
    const reloco::io::http_server_options options;
    const auto s = co_await co_await l.accept();
    connection c(options);
    co_await c.open(net.io(), s);
    while (co_await co_await c.next())
      co_await co_await c.respond(200, "text/plain", c.request().target);
  };
  const auto ask = [](const stack &net, const test_cell<outcome> &o) -> reloco::local_task<void> {
    auto s = co_await co_await bootldr::tcp_connect(net, right_ip, 80);
    co_await co_await reloco::io::async_write(
        net.io(), s,
        text("GET /one HTTP/1.1\r\nHost: b\r\n\r\nGET /two HTTP/1.1\r\nHost: b\r\nConnection: close\r\n\r\n")
            .as_bytes());
    reloco::array<std::byte, 1000> all{};
    std::size_t size = 0;
    while (const std::size_t n =
               co_await co_await reloco::io::async_read_some(net.io(), s, all.as_span().subspan(size)))
      size += n;
    const auto seen = reloco::span<const std::byte>(all.as_span().first(size)).cast_to<const char>();
    const text answer(seen.data(), seen.size());
    EXPECT_NE(answer.find("/one"), text::npos);
    EXPECT_NE(answer.find("/two"), text::npos);
    o->bytes_seen = size;
  };
  const test_cell<outcome> server, client;
  start(note(serve(*right), server));
  start(note(ask(*left, client), client));
  EXPECT_TRUE(run_until([&] { return server->done && client->done; }));
  EXPECT_FALSE(server->why.has_value());
  EXPECT_FALSE(client->why.has_value());
  EXPECT_GT(client->bytes_seen, 0u);
}

#endif // RELOCO_HAS_COROUTINES
