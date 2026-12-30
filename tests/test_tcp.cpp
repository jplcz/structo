// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// TCP without sockets: segments, and two connections with a simulated network between them.

#include <gtest/gtest.h>

#include "test_cell.hpp"

#include <structo/net/tcp_connection.hpp>

#include <reloco/array.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/span.hpp>
#include <reloco/vector.hpp>

using namespace structo::net;

#if RELOCO_HAS_COROUTINES

namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

constexpr ipv4_address host_a{10, 0, 0, 1};
constexpr ipv4_address host_b{10, 0, 0, 2};
constexpr tcp_endpoints a_to_b{host_a, host_b, 50000, 80};
constexpr tcp_endpoints b_to_a{host_b, host_a, 80, 50000};

struct packet {
  reloco::array<u8, 1500> bytes{};
  std::size_t size = 0;
  u64 due = 0;
  u64 number = 0;
  bool to_b = false;
  bool used = false;
};

/** Two connections, and a network that delays, loses, repeats and reorders. */
struct RELOCO_OWNER network {
  reloco::vector<u8> memory;
  reloco::vector<packet> wire;
  reloco::optional<tcp_connection> a{}, b{};
  u64 now = 1000;
  u64 random = 1;
  unsigned delay = 5;
  unsigned jitter = 0;
  unsigned loss = 0;       // per mille
  unsigned duplicates = 0; // per mille
  u64 packets = 0;
  unsigned sent = 0; // segments, and those with data
  unsigned with_data = 0;
  int drop_next = -1; // the n-th data segment from now is lost
  tcp_config cfg{};
  std::size_t buffer = 0;

  explicit network(std::size_t size, const tcp_config &c = {}) : cfg(c), buffer(size) {
    EXPECT_TRUE(memory.try_resize(reloco::saturating_product(size, 4U)).has_value());
    EXPECT_TRUE(wire.try_resize(512).has_value());
    const auto m = reloco::span<u8>(memory);
    RELOCO_UNSAFE("memory does not change size, and outlives both connections") {
      const auto all = *reloco::unsafe_unbound(&m);
      a.emplace(all.subspan(0, size), all.subspan(size, size), cfg);
      b.emplace(all.nth_chunk(2, size), all.nth_chunk(3, size), cfg);
    }
  }
  u32 dice() noexcept {
    random = random * 6364136223846793005u + 1442695040888963407u;
    return static_cast<u32>(random >> 33);
  }
  void put(const packet &p) {
    const u64 due = now + delay + (jitter != 0 ? dice() % jitter : 0);
    for (packet &q : wire)
      if (!q.used) {
        q = p;
        q.used = true;
        q.number = ++packets;
        q.due = due;
        return;
      }
    ADD_FAILURE() << "too many packets on the wire";
  }
  bool emit(bool from_a) {
    packet p;
    p.to_b = from_a;
    p.size = (from_a ? *a : *b).emit(now, p.bytes.as_span());
    if (p.size == 0)
      return false;
    ++sent;
    const bool data = p.size > 20 && p.size != 28; // not a SYN with its options
    with_data += data ? 1 : 0;
    if (data && drop_next >= 0 && drop_next-- == 0)
      return true;
    if (dice() % 1000 < loss)
      return true;
    put(p);
    if (dice() % 1000 < duplicates)
      put(p);
    return true;
  }
  void deliver(const packet &p) {
    const auto s = parse_tcp(reloco::span<const u8>(p.bytes.as_span().first(p.size)), p.to_b ? host_a : host_b,
                             p.to_b ? host_b : host_a);
    ASSERT_TRUE(s.has_value());
    if (p.to_b && s->has(tcp_flag::syn) && !s->has(tcp_flag::ack) && b->state() == tcp_state::closed && !b->opened()) {
      b->accept(b_to_a, *s, 0xFFFF'FF00u, now); // wraps soon
      return;
    }
    (p.to_b ? *b : *a).receive(*s, now);
  }
  void flush() {
    for (int i = 0; i < 400 && (emit(true) || emit(false)); ++i) {
    }
  }
  /** Runs for @p ms. */
  void run(u64 ms) {
    const u64 end = reloco::saturating_sum(now, ms);
    for (;;) {
      flush();
      u64 next = end;
      for (const packet &p : wire)
        next = p.used && p.due < next ? p.due : next;
      for (const auto t : {a->deadline(), b->deadline()})
        next = t && *t < next ? *t : next;
      now = next > now ? next : now;
      std::size_t first = wire.size();
      for (std::size_t i = 0; i < wire.size(); ++i)
        if (wire[i].used && wire[i].due <= now &&
            (first == wire.size() || wire[i].due < wire[first].due ||
             (wire[i].due == wire[first].due && wire[i].number < wire[first].number)))
          first = i;
      if (first != wire.size()) {
        const packet p = wire[first];
        wire[first].used = false;
        deliver(p);
      } else if (now >= end) {
        return;
      }
    }
  }
  void open() {
    a->connect(a_to_b, 0xFFFF'F000u, now);
    run(100);
    ASSERT_EQ(a->state(), tcp_state::established);
    ASSERT_EQ(b->state(), tcp_state::established);
  }
};

u8 pattern(std::size_t i) noexcept { return static_cast<u8>(i * 31 + i / 251); }

/** Writes and reads @p total bytes from one end to the other; how long it took. */
u64 transfer(network &n, bool from_a, std::size_t total, u64 limit = 600'000) {
  std::size_t written = 0, got = 0;
  const u64 start = n.now;
  const u64 step = limit > 1'000'000 ? 20 : 1; // how often the programs look
  while (got < total && n.now - start < limit) {
    reloco::array<u8, 700> buf{};
    while (written < total) {
      const std::size_t want = total - written < buf.size() ? total - written : buf.size();
      for (std::size_t i = 0; i < want; ++i)
        buf[i] = pattern(written + i);
      const std::size_t w = (from_a ? *n.a : *n.b).write(reloco::span<const u8>(buf.as_span().first(want)));
      written += w;
      if (w == 0)
        break;
    }
    while (const std::size_t r = (from_a ? *n.b : *n.a).read(buf.as_span())) {
      for (std::size_t i = 0; i < r; ++i)
        if (buf[i] != pattern(got + i)) {
          ADD_FAILURE() << "wrong byte at " << got + i;
          return 0;
        }
      got += r;
    }
    n.run(step);
  }
  EXPECT_EQ(got, total);
  return n.now - start;
}

} // namespace

TEST(TcpSegment, BuildAndParse) {
  reloco::array<u8, 64> out{};
  tcp_segment s;
  s.src_port = 1234;
  s.dst_port = 80;
  s.seq = 0x01020304;
  s.ack = 0xA0B0C0D0;
  s.flags = tcp_flag::syn | tcp_flag::ack;
  s.window = 4096;
  s.mss = 1460;
  s.window_scale = std::uint8_t{3};
  out[28] = 'h';
  out[29] = 'i';
  out[30] = '!';
  const auto n = build_tcp(s, 3, host_a, host_b, out.as_span());
  ASSERT_TRUE(n.has_value());
  EXPECT_EQ(*n, 31u);
  const reloco::array<u8, 64> good = out;
  const auto bytes = good.as_span().first(*n);
  const auto p = parse_tcp(bytes, host_a, host_b);
  ASSERT_TRUE(p.has_value());
  EXPECT_EQ(p->src_port, 1234);
  EXPECT_EQ(p->seq, 0x01020304u);
  EXPECT_EQ(p->ack, 0xA0B0C0D0u);
  EXPECT_EQ(p->mss, 1460);
  EXPECT_EQ(p->window_scale.value_or(0), 3);
  EXPECT_EQ(p->payload.size(), 3u);
  EXPECT_EQ(p->payload[2], '!');
  EXPECT_EQ(p->length(), 4u);
  EXPECT_FALSE(parse_tcp(bytes, host_a, host_a).has_value()); // the addresses are part of the checksum
  EXPECT_FALSE(parse_tcp(bytes.first(19), host_a, host_b).has_value());
  out[30] = '?';
  EXPECT_FALSE(parse_tcp(reloco::span<const u8>(out.as_span().first(*n)), host_a, host_b).has_value());
  EXPECT_FALSE(build_tcp(s, 40, host_a, host_b, out.as_span()).has_value());
}

TEST(TcpSegment, HostileOptions) {
  // Every length of an option, also those that reach past the header.
  for (unsigned kind = 0; kind < 256; ++kind)
    for (unsigned length = 0; length < 48; ++length) {
      reloco::array<u8, 40> d{};
      d[12] = 0xA0;
      d[13] = tcp_flag::syn;
      d[20] = static_cast<u8>(kind);
      d[21] = static_cast<u8>(length);
      d[38] = 2; // an option cut off by the end of the header
      d[39] = 4;
      const std::uint16_t sum = internet_checksum(reloco::span<const u8>(d.as_span()),
                                                  ipv4_pseudo_header_sum(host_a, host_b, ip_proto_tcp, d.size()));
      d[16] = static_cast<u8>(sum >> 8);
      d[17] = static_cast<u8>(sum);
      EXPECT_TRUE(parse_tcp(reloco::span<const u8>(d.as_span()), host_a, host_b).has_value());
    }
}

TEST(TcpConnection, OpenTransferClose) {
  network n(4096);
  n.open();
  EXPECT_EQ(n.sent, 3u); // SYN, SYN-ACK, ACK
  transfer(n, true, 10'000);
  transfer(n, false, 10'000);
  n.a->finish();
  n.run(100);
  EXPECT_EQ(n.a->state(), tcp_state::fin_wait_2);
  EXPECT_EQ(n.b->state(), tcp_state::close_wait);
  EXPECT_TRUE(n.b->at_end());
  EXPECT_EQ(n.a->writable(), 0u);
  transfer(n, false, 9'000); // half closed: the other direction goes on
  n.b->finish();
  n.run(100);
  EXPECT_EQ(n.b->state(), tcp_state::closed);
  EXPECT_FALSE(n.b->failure().has_value());
  EXPECT_EQ(n.a->state(), tcp_state::time_wait);
  EXPECT_TRUE(n.a->at_end());
  n.run(11'000);
  EXPECT_EQ(n.a->state(), tcp_state::closed);
  EXPECT_FALSE(n.a->deadline().has_value());
}

TEST(TcpConnection, BothCloseAtOnce) {
  network n(4096);
  n.open();
  n.a->finish();
  n.b->finish();
  n.run(100);
  EXPECT_EQ(n.a->state(), tcp_state::time_wait);
  EXPECT_EQ(n.b->state(), tcp_state::time_wait);
}

TEST(TcpConnection, BothOpenAtOnce) {
  network n(4096);
  n.a->connect(a_to_b, 100, n.now);
  n.b->connect(b_to_a, 200, n.now);
  n.run(100);
  EXPECT_EQ(n.a->state(), tcp_state::established);
  EXPECT_EQ(n.b->state(), tcp_state::established);
  transfer(n, true, 5'000);
}

TEST(TcpConnection, FinWithTheLastData) {
  network n(4096);
  n.open();
  const unsigned before = n.with_data;
  const reloco::array<u8, 5> hello{'h', 'e', 'l', 'l', 'o'};
  EXPECT_EQ(n.a->write(hello.as_span()), 5u);
  n.a->finish();
  n.run(100);
  EXPECT_EQ(n.with_data, before + 1);
  EXPECT_FALSE(n.b->at_end());
  reloco::array<u8, 8> buf{};
  EXPECT_EQ(n.b->read(buf.as_span()), 5u);
  EXPECT_TRUE(n.b->at_end());
}

TEST(TcpConnection, LossyNetworks) {
  // Whatever the network does short of silence, the bytes arrive, in order, once.
  for (const unsigned loss : {0u, 20u, 100u, 250u})
    for (u64 seed = 1; seed <= 12; ++seed) {
      tcp_config cfg;
      cfg.mss = seed % 3 == 0 ? 1460 : 536;
      cfg.nodelay = seed % 2 == 0;
      cfg.retries = 30;
      cfg.connect_retries = 30;
      network n(seed % 4 == 0 ? 2000 : 9000, cfg);
      n.random = seed * 7919;
      n.loss = loss;
      n.duplicates = 50;
      n.jitter = static_cast<unsigned>(seed % 5) * 10;
      n.a->connect(a_to_b, static_cast<u32>(seed) * 0x4000'0000u - 3000, n.now);
      n.run(120'000);
      ASSERT_TRUE(n.a->opened() && n.b->opened()) << loss << ' ' << seed;
      transfer(n, true, 60'000, 6'000'000);
      transfer(n, false, 30'000, 6'000'000);
      n.a->finish();
      n.b->finish();
      n.run(600'000);
      EXPECT_TRUE(n.b->at_end()) << loss << ' ' << seed;
      EXPECT_TRUE(n.a->at_end()) << loss << ' ' << seed;
      if (::testing::Test::HasFailure())
        return;
    }
}

TEST(TcpConnection, FastRetransmitDoesNotWaitForTheTimer) {
  tcp_config cfg;
  cfg.min_rto_ms = 5'000;
  network n(32'000, cfg);
  n.open();
  transfer(n, true, 20'000);
  const unsigned before = n.with_data;
  n.drop_next = 3;
  EXPECT_LT(transfer(n, true, 20'000), 1'000u);
  EXPECT_LE(n.with_data - before, 20'000u / 536 + 3); // only the lost one was sent twice
}

TEST(TcpConnection, ClosedWindowIsProbed) {
  network n(2000);
  n.open();
  reloco::array<u8, 2000> data{};
  for (std::size_t i = 0; i < data.size(); ++i)
    data[i] = pattern(i);
  EXPECT_EQ(n.a->write(data.as_span()), 2000u);
  n.run(1'000);
  EXPECT_EQ(n.a->write(data.as_span()), 2000u);
  n.run(600'000); // nobody reads for ten minutes, and the connection lives
  EXPECT_EQ(n.a->state(), tcp_state::established);
  EXPECT_EQ(n.b->readable(), 2000u);
  reloco::array<u8, 2000> out{};
  // The news of the open window is lost; the next probe finds it.
  EXPECT_EQ(n.b->read(out.as_span()), 2000u);
  n.loss = 1000;
  n.flush();
  n.loss = 0;
  n.run(61'000);
  EXPECT_EQ(n.b->readable(), 2000u);
  EXPECT_EQ(n.b->read(out.as_span()), 2000u);
  EXPECT_EQ(out[1999], pattern(1999));
}

TEST(TcpConnection, ManySmallReadsKeepBigSegments) {
  network n(3000);
  n.open();
  reloco::array<u8, 3000> data{};
  (void)n.a->write(data.as_span());
  n.run(500);
  (void)n.a->write(data.as_span());
  const unsigned before = n.with_data;
  reloco::array<u8, 10> little{};
  for (int i = 0; i < 300; ++i) {
    EXPECT_EQ(n.b->read(little.as_span()), 10u);
    n.run(2);
  }
  EXPECT_LE(n.with_data - before, 12u); // six or so, and probes; not one for every ten bytes
}

TEST(TcpConnection, SilentPeerTimesOut) {
  network n(4096);
  n.open();
  n.loss = 1000;
  const reloco::array<u8, 1> x{1};
  (void)n.a->write(x.as_span());
  n.run(400'000);
  EXPECT_EQ(n.a->state(), tcp_state::closed);
  EXPECT_EQ(n.a->failure().value_or(reloco::error::io_error), reloco::error::timed_out);
  // The same before the connection opens.
  network m(4096);
  m.loss = 1000;
  m.a->connect(a_to_b, 1, m.now);
  m.run(200'000);
  EXPECT_EQ(m.a->failure().value_or(reloco::error::io_error), reloco::error::timed_out);
  EXPECT_EQ(m.sent, 6u);
}

TEST(TcpConnection, KeepaliveFindsADeadPeer) {
  tcp_config cfg;
  cfg.keepalive_ms = 10'000;
  network n(4096, cfg);
  n.open();
  n.run(600'000);
  EXPECT_EQ(n.a->state(), tcp_state::established);
  n.loss = 1000;
  n.run(60'000);
  EXPECT_EQ(n.a->failure().value_or(reloco::error::io_error), reloco::error::timed_out);
}

TEST(TcpConnection, AbortAndRelease) {
  {
    network n(4096);
    n.open();
    n.a->abort();
    n.run(100);
    EXPECT_EQ(n.b->failure().value_or(reloco::error::io_error), reloco::error::connection_reset);
  }
  { // released with everything read: an orderly end, even if the other side takes its time
    network n(4096);
    n.open();
    n.a->release(n.now);
    n.run(100);
    EXPECT_EQ(n.b->state(), tcp_state::close_wait);
    n.run(70'000);
    EXPECT_EQ(n.a->state(), tcp_state::closed);
  }
  { // released, but the other side goes on sending
    network n(4096);
    n.open();
    n.a->release(n.now);
    n.run(100);
    const reloco::array<u8, 1> x{1};
    (void)n.b->write(x.as_span());
    n.run(100);
    EXPECT_EQ(n.b->failure().value_or(reloco::error::io_error), reloco::error::connection_reset);
  }
  { // released with data that nobody read
    network n(4096);
    n.open();
    const reloco::array<u8, 1> x{1};
    (void)n.b->write(x.as_span());
    n.run(100);
    n.a->release(n.now);
    n.run(100);
    EXPECT_EQ(n.b->failure().value_or(reloco::error::io_error), reloco::error::connection_reset);
  }
}

namespace {
/** What connection @p c answers to a crafted segment. */
reloco::optional<tcp_segment> reply(tcp_connection &c, u64 now, reloco::array<u8, 1500> &out) {
  const std::size_t n = c.emit(now, out.as_span());
  if (n == 0)
    return reloco::nullopt;
  const auto s = parse_tcp(reloco::span<const u8>(out.as_span().first(n)), host_b, host_a);
  EXPECT_TRUE(s.has_value());
  return s ? reloco::optional<tcp_segment>(*s) : reloco::nullopt;
}
} // namespace

TEST(TcpConnection, BlindAttacksAreAnsweredNotObeyed) {
  network n(4096);
  n.open();
  reloco::array<u8, 1500> out{};
  tcp_segment s;
  s.src_port = 50000;
  s.dst_port = 80;
  const u32 next = 0xFFFF'F001u; // what b expects
  s.flags = tcp_flag::rst;
  s.seq = next + 100; // in the window, but not the next
  n.b->receive(s, n.now);
  EXPECT_EQ(n.b->state(), tcp_state::established);
  auto r = reply(*n.b, n.now, out);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->ack, next);
  s.seq = next + 100'000; // outside: ignored
  n.b->receive(s, n.now);
  EXPECT_FALSE(reply(*n.b, n.now, out).has_value());
  s.flags = tcp_flag::syn;
  s.seq = next + 5;
  n.b->receive(s, n.now);
  EXPECT_EQ(n.b->state(), tcp_state::established);
  EXPECT_TRUE(reply(*n.b, n.now, out).has_value());
  s.flags = tcp_flag::ack; // acknowledges what was never sent
  s.seq = next;
  s.ack = 0x5000'0000;
  n.b->receive(s, n.now);
  EXPECT_EQ(n.b->state(), tcp_state::established);
  EXPECT_TRUE(reply(*n.b, n.now, out).has_value());
  s.flags = tcp_flag::rst;
  n.b->receive(s, n.now);
  EXPECT_EQ(n.b->state(), tcp_state::closed);
}

TEST(TcpConnection, RefusedAndConfused) {
  network n(4096);
  n.a->connect(a_to_b, 1000, n.now);
  reloco::array<u8, 1500> out{};
  EXPECT_NE(n.a->emit(n.now, out.as_span()), 0u);
  tcp_segment s;
  s.src_port = 80;
  s.dst_port = 50000;
  s.flags = tcp_flag::rst | tcp_flag::ack;
  s.ack = 77; // not for this attempt
  n.a->receive(s, n.now);
  EXPECT_EQ(n.a->state(), tcp_state::syn_sent);
  s.flags = tcp_flag::ack; // left over from an old connection: it gets a reset
  n.a->receive(s, n.now);
  const std::size_t size = n.a->emit(n.now, out.as_span());
  const auto r = parse_tcp(reloco::span<const u8>(out.as_span().first(size)), host_a, host_b);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->flags, tcp_flag::rst);
  EXPECT_EQ(r->seq, 77u);
  s.flags = tcp_flag::rst | tcp_flag::ack;
  s.ack = 1001;
  n.a->receive(s, n.now);
  EXPECT_EQ(n.a->failure().value_or(reloco::error::io_error), reloco::error::connection_refused);
}

TEST(TcpConnection, GarbageNeverBreaksIt) {
  // Segments with random numbers, flags and lengths, near the window and far from it: no assertion, and never more data
  // than the buffer holds.
  for (u64 seed = 1; seed <= 200; ++seed) {
    network n(1000);
    n.random = seed;
    n.open();
    reloco::array<u8, 1500> data{};
    reloco::array<u8, 1500> out{};
    for (int i = 0; i < 300; ++i) {
      tcp_segment s;
      s.src_port = 50000;
      s.dst_port = 80;
      s.seq = 0xFFFF'F001u + n.dice() % 3000 - 500;
      s.ack = 0xFFFF'FF01u + n.dice() % 3000 - 500;
      s.flags = static_cast<u8>(n.dice() % 50 == 0 ? n.dice() : tcp_flag::ack | (n.dice() % 40 == 0 ? 1 : 0));
      s.window = static_cast<std::uint16_t>(n.dice());
      s.payload = reloco::span<const u8>(data.as_span().first(n.dice() % 1200));
      n.b->receive(s, n.now);
      EXPECT_LE(n.b->readable(), 1000u);
      if (n.dice() % 3 == 0) {
        const std::size_t want = n.dice() % 700;
        (void)n.b->read(out.as_span().first(want));
      }
      if (n.dice() % 3 == 0) {
        const std::size_t want = n.dice() % 700;
        (void)n.b->write(reloco::span<const u8>(data.as_span().first(want)));
      }
      if (n.dice() % 60 == 0)
        n.b->finish();
      for (int k = 0; k < 20 && n.b->emit(n.now, out.as_span()) != 0; ++k) {
      }
      n.now += n.dice() % 300;
    }
  }
}

TEST(TcpConnection, LargeWindowsAreScaled) {
  tcp_config cfg;
  cfg.mss = 1460;
  network n(200'000, cfg);
  n.delay = 50;
  n.a->connect(a_to_b, 1, n.now);
  n.run(400);
  ASSERT_EQ(n.b->state(), tcp_state::established);
  // 100 ms there and back: 64 KiB a round trip would take 1.5 s for the last part alone.
  transfer(n, true, 500'000);
  EXPECT_LT(transfer(n, true, 1'000'000), 1'200u);
}

#endif // RELOCO_HAS_COROUTINES
