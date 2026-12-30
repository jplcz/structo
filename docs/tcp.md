<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# TCP

`include/structo/bootldr/tcp_socket.hpp`, `include/structo/net/tcp_connection.hpp`, `include/structo/net/tcp.hpp`

> **Warning:** the network stack is **not meant for production devices**: see [netstack_bootloader.md](netstack_bootloader.md). TCP itself is neither encrypted nor authenticated; put TLS on it for that.

Connections on a [`bootldr::netstack`](netstack_bootloader.md). A `tcp_stream` is a stream as in `reloco/io/stream.hpp`:
what reloco has for streams (buffered reading, copying, TLS, HTTP, WebSocket, MQTT) works on it. C++20 only.

## Connecting

```cpp
#include <reloco/io/stream.hpp>
#include <structo/bootldr/netstack.hpp>

reloco::local_task<void> ask(const structo::bootldr::netstack<1500> &net) {
  auto s = co_await co_await structo::bootldr::tcp_connect(net, {192, 168, 7, 1}, 7);
  co_await co_await reloco::io::async_write(net.io(), s, request);
  reloco::array<std::byte, 128> buf{};
  while (const std::size_t n = co_await co_await reloco::io::async_read_some(net.io(), s, buf.as_span()))
    use(buf.as_span().first(n));
}
```

`tcp_connect` fails with `connection_refused`, `timed_out`, `invalid_state` (the stack has no address yet) or
`capacity_exceeded` (`max_connections`). Destroying the stream ends the connection in the background: what was written
still arrives, and then the end; if this side left data unread, the other side gets a reset. `async_finish` ends only
this side's half. `abort()` breaks the connection off.

## Listening

```cpp
reloco::local_task<void> serve(const structo::bootldr::netstack<1500> &net) {
  structo::bootldr::tcp_listener l(net);
  co_await l.listen(80);
  const reloco::io::http_server_options options;
  for (;;) {
    const auto s = co_await co_await l.accept();
    reloco::io::http_server_connection<structo::bootldr::tcp_stream> c(options);
    co_await c.open(net.io(), s);
    while (co_await co_await c.next())
      co_await co_await c.respond(200, "text/plain", "hello\n");
  }
}
```

One connection at a time here; hand each stream to a task of its own to serve several.
`examples/baremetal_qemu_virt_drivers` has both as a test.

## Lifetimes

Streams and listeners borrow the stack. End the tasks that hold them before the stack goes, as with a `task_handle`
declared after it. A stream must stay in place while an operation runs on it.

## Settings

`netstack_config::tcp`:

| Field | Meaning |
| --- | --- |
| `secret` | Key for the first sequence numbers. **Set it to random bytes at every start** (`hw_rng.md`); without that, others can guess the numbers and inject data. |
| `receive_buffer`, `send_buffer` | Per connection, from the stack's allocator. A connection carries at most one buffer per round trip. |
| `max_connections` | Including those that only wait for their end. |
| `protocol` | `net::tcp_config`: retries and their times, `nodelay`, keep-alive, how long ports stay taken after the end. |

## What it does

Window scaling, out-of-order data (up to four holes), delayed acknowledgements, retransmission by measured round-trip
times (RFC 6298), slow start, congestion avoidance and fast recovery (RFC 5681, 6582), probing of closed windows. Blind
resets and SYNs get an answer instead of an effect (RFC 5961). At most `backlog` connections of a listener wait to be
opened or accepted; there are no SYN cookies.

Path MTU discovery works with IPv6; IPv4 routers' "fragmentation needed" is ignored.

Not supported: selective acknowledgements, timestamps, urgent data.

## Without the stack

`net::tcp_connection` is the protocol as a state machine without I/O: it takes segments and the time and says what to
send, in memory the caller provides. It allocates nothing.

```cpp
structo::net::tcp_connection c(rx_memory, tx_memory, config);
c.connect(endpoints, initial_sequence, now);
// In a loop:
while (const std::size_t n = c.emit(now, out))
  send_ip(out.first(n));
// Wait for a segment, for c.deadline(), or for the program to read or write; then:
c.receive(*structo::net::parse_tcp(ip.payload, ip.header.src, ip.header.dst), now);
```
