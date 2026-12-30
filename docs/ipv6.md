<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# IPv6

`include/structo/net/ipv6.hpp`, `ip_address.hpp`, `icmpv6.hpp`, `ipv6_interface.hpp`, `dhcpv6.hpp`, `dhcpv6_client.hpp`

> **Warning:** the network code is **not meant for production devices**: any node of the link can pretend to be a router
> or a neighbour, as with ARP.

IPv6 on Ethernet, next to IPv4: neighbour discovery, addresses from router advertisements (SLAAC) or DHCPv6, multicast
listener reports, ping, and TCP and UDP sockets that take addresses of either family. It is opt-in: stacks built
without it contain none of it. C++20 only.

## On a network stack

```cpp
#include <structo/bootldr/netstack.hpp>

using namespace structo;

reloco::array<net::ipv6_neighbor, 16> neighbors{};       // a slot for each node talked to at once
net::ipv6_options options;
options.secret = reloco::siphash_key{random64(), random64()}; // kept by the device; see "Addresses"
net::ipv6_port v6{mac, neighbors, options};

hw::ethernet_device<1500, 8, true> eth{raw_nic, clock, v6};   // `true`: speaks IPv6
bootldr::netstack<1500, true> stack{reactor, hw::net_device_ref{eth}, cfg};
(void)stack.start();

while (!stack.ready_ipv6())                              // an address that is good beyond the link
  co_await co_await reloco::io::sleep_for(reactor, reloco::duration::from_millis(100));
auto s = co_await co_await bootldr::tcp_connect(stack, net::ipv6_address{0x2001, 0xdb8, 0, 0, 0, 0, 0, 1}, 80);
```

- Sockets take a `net::ip_address`, which an `ipv4_address` and an `ipv6_address` turn into. Listeners and bound UDP
  sockets take both families; `udp_received::source` and `tcp_stream::endpoints()` say which it was.
- `net::ipv6_address(reloco::net::ipv6_address::parse(text)->octets())` makes one from text.
- `stack.dns_server(i)` lists the DNS servers from router advertisements, DHCPv6 and DHCP, for reloco's resolver.
- The largest datagram that surely gets through is 1280 bytes with its headers (1232 of UDP data). TCP learns what the
  path carries by itself.
- The network card must deliver multicast frames: all of them, or those of the groups in use. `ethernet_nic` has
  `set_promiscuous` and `add_multicast` for drivers that filter.

## Addresses

| Kind | Where from |
|---|---|
| Link-local (`fe80::`) | always there |
| Global | one for each prefix with the "autonomous" flag in router advertisements |
| By DHCPv6 | if advertisements have the "managed" flag and `netstack_config::dhcpv6` is on |
| By hand | `v6.borrow_mut()->add_address(...)`, `add_router(...)` |

Without a `secret`, their last half is made from the MAC address, by which others can follow a device from network to
network. With one, it is a hash (RFC 7217): the same whenever the device comes back, and unrelated elsewhere. The
secret must stay the same over restarts for that.

Every address is checked for duplicates first, which takes one to two seconds. An address that is taken is replaced by
another if there is a secret, declined if it came from DHCPv6, and otherwise not used (`ipv6_address_state::duplicate`).

## Without the stack

`ipv6_interface` and `dhcpv6_client` do no I/O and know no clock: they are given packets and the time, and say what to
send. Their headers show how.

## What is missing

- Reassembly of fragments (they are dropped, as with IPv4) and packets with a routing header that goes on.
- Redirects are ignored: traffic still arrives, by way of the first router.
- Links other than Ethernet: PPP and SLIP carry IPv4 only. DHCP options other than addresses and DNS servers.
