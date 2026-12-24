// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file tftp.hpp
 * @brief `structo::bootldr::tftp_client`: a coroutine TFTP client (RFC 1350, octet mode, lock-step,
 * 512-byte blocks) that runs on a `bootldr::netstack` through a `udp_socket`. C++20 only.
 *
 * It uses the stack's UDP socket (heap-allocated queue and packets, ephemeral local port), so any number
 * of other sockets and the ping responder keep working during a transfer. A transfer is a task: spawn it
 * on the reactor (`reloco::io::spawn`), or `co_await` it from another task. One transfer at a time per client object;
 * use several clients for parallel transfers.
 *
 * Timing uses the reactor clock (via the timed `udp_socket::receive_from`): the last packet
 * is retransmitted after `tftp_options::timeout_ms` of silence, `max_retries` times, then the transfer fails with
 * `error::timed_out`. Received data is handed over per block, so a bootloader can write it to flash
 * as it arrives, or use the `span` overloads to read into / send from a memory region.
 *
 * Errors: `timed_out`; `not_found` / `permission_denied` / `invalid_state` for a server ERROR of
 * code 1 / 2 / anything else (the raw code is in `server_error()`); `out_of_range` if the
 * destination memory is too small; `invalid_state` if the stack has no address yet.
 *
 * @code
 * structo::bootldr::netstack<1006> net{r, nic, cfg};         // a started stack with an address (static, DHCP or PPP)
 * structo::bootldr::tftp_client tftp{net};                 // uses the stack's UDP; default options
 *
 * reloco::local_task<void> load_kernel(structo::bootldr::tftp_client &tftp, std::uint8_t *dst, std::size_t cap) {
 *   // Download "boot.bin" from the server 192.168.7.1 (port 69) straight into memory at `dst`.
 *   // Inner co_await: run the transfer and get a result; outer co_await: unwrap it (the task ends with the error
 * otherwise). std::size_t size = co_await co_await tftp.get({192, 168, 7, 1}, "boot.bin", {dst, cap});
 *   // ... `size` bytes were stored; verify and jump ...
 * }
 *
 * // Streaming: `sink` is called with every block (<= 512 bytes) in order; return an error to abort the transfer.
 * struct flash_sink { reloco::result<void> operator()(reloco::span<const std::uint8_t> block) noexcept; };
 * //   total = co_await co_await tftp.get(server, "boot.bin", my_flash_sink);
 * @endcode
 */

#include "udp_socket.hpp"

#include "../net/tftp.hpp"

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>

#if RELOCO_HAS_COROUTINES

namespace structo::bootldr {

/** @brief Tunables of a `tftp_client`. */
struct tftp_options {
  std::uint32_t timeout_ms = 1000;                   ///< Silence before the last packet is retransmitted.
  unsigned max_retries = 5;                          ///< Retransmissions before the transfer fails with `timed_out`.
  std::uint16_t server_port = net::tftp_server_port; ///< Port of the server's request listener.
  std::size_t max_queue = 4;                         ///< Datagrams the socket may buffer (lock-step needs few).
};

class RELOCO_OWNER tftp_client {
public:
  explicit tftp_client(const udp_demux &stack RELOCO_LIFETIMEBOUND, const tftp_options &opts = {}) noexcept
      : stack_(stack), opts_(opts), sock_(stack, opts.max_queue) {}

  /** @brief Code of the last ERROR packet the server sent (0 if none). */
  [[nodiscard]] std::uint16_t server_error() const noexcept { return server_error_; }
  /** @brief Bytes transferred so far by the current or last transfer. */
  [[nodiscard]] std::size_t transferred() const noexcept { return transferred_; }
  [[nodiscard]] bool busy() const noexcept { return busy_; }

  /**
   * @brief Downloads `filename`, calling `sink` per block; completes with the total size. `sink` (Rust's
   * `impl FnMut(&[u8]) -> Result<()>`) receives each block in order; an error aborts the transfer and is its result.
   */
  template <typename Sink>
  [[nodiscard]] reloco::local_task<std::size_t> get(net::ipv4_address server, reloco::string_view filename,
                                                    Sink &sink RELOCO_LIFETIMEBOUND) noexcept {
    if (busy_)
      co_await reloco::unexpected(reloco::error::busy);
    reset();
    const busy_guard guard{busy_};
    auto b = sock_.bind(0);
    if (!b)
      co_await reloco::unexpected(b.error());
    struct RELOCO_POINTER closer {
      udp_socket &s;
      explicit closer(udp_socket &sock RELOCO_LIFETIMEBOUND) noexcept : s(sock) {}
      ~closer() { s.close(); }
      closer(const closer &) = delete;
      closer &operator=(const closer &) = delete;
      closer(closer &&) = delete;
      closer &operator=(closer &&) = delete;
    } close_on_exit{sock_}; // the socket is reached through it from here on

    reloco::array<std::uint8_t, net::tftp_max_packet> tx{};
    reloco::array<std::uint8_t, net::tftp_max_packet + 8> rx{};
    auto req = net::build_tftp_request(net::tftp_rrq, filename, reloco::span<std::uint8_t>(tx));
    if (!req)
      co_await reloco::unexpected(req.error());
    std::size_t tx_len = *req;
    std::uint16_t block = 0; // last block accepted in order
    std::uint16_t peer_port = opts_.server_port;
    bool tid_known = false;
    unsigned retries = 0;

    co_await co_await close_on_exit.s.send_to(server, peer_port, reloco::span<const std::uint8_t>(tx.data(), tx_len));
    std::uint64_t deadline = now_ms(stack_.io()) + opts_.timeout_ms;
    for (;;) {
      auto r = co_await wait_datagram(close_on_exit.s, stack_, reloco::span<std::uint8_t>(rx), deadline);
      if (!r) {
        if (r.error() != reloco::error::timed_out || ++retries > opts_.max_retries)
          co_await reloco::unexpected(r.error());
        // Silence: repeat our last packet (the request, or the latest ACK).
        co_await co_await close_on_exit.s.send_to(server, peer_port,
                                                  reloco::span<const std::uint8_t>(tx.data(), tx_len));
        deadline = now_ms(stack_.io()) + opts_.timeout_ms;
        continue;
      }
      if (r->source != server || r->truncated || (tid_known && r->source_port != peer_port))
        continue;
      auto p = net::parse_tftp(reloco::span<const std::uint8_t>(rx.data(), r->size));
      if (!p)
        continue;
      if (p->opcode == net::tftp_error) {
        server_error_ = p->error_code;
        co_await reloco::unexpected(remote_error(p->error_code));
      }
      if (p->opcode != net::tftp_data)
        continue;
      if (!tid_known) {
        if (p->block != 1)
          continue;
        peer_port = r->source_port;
        tid_known = true;
      }
      if (p->block == static_cast<std::uint16_t>(block + 1)) {
        auto s = sink(p->data);
        if (!s)
          co_await reloco::unexpected(s.error());
        transferred_ += p->data.size();
        ++block;
        auto ack = net::build_tftp_ack(block, reloco::span<std::uint8_t>(tx));
        tx_len = *ack;
        retries = 0;
        co_await co_await close_on_exit.s.send_to(server, peer_port,
                                                  reloco::span<const std::uint8_t>(tx.data(), tx_len));
        if (p->data.size() < net::tftp_block_size)
          co_return transferred_;
        deadline = now_ms(stack_.io()) + opts_.timeout_ms;
      } else if (p->block == block && block != 0) {
        // The server did not see our ACK: send it again.
        co_await co_await close_on_exit.s.send_to(server, peer_port,
                                                  reloco::span<const std::uint8_t>(tx.data(), tx_len));
        deadline = now_ms(stack_.io()) + opts_.timeout_ms;
      }
    }
  }

  /** @brief Downloads `filename` into `dst` (`error::out_of_range` if it does not fit); completes with the size. */
  [[nodiscard]] reloco::local_task<std::size_t> get(net::ipv4_address server, reloco::string_view filename,
                                                    reloco::span<std::uint8_t> dst) noexcept {
    mem_sink ms{dst, 0};
    co_return co_await co_await get(server, filename, ms);
  }

  /**
   * @brief Uploads to `filename`, pulling blocks from `source`; completes with the total size. `source` (Rust's
   * `impl FnMut(&mut [u8]) -> Result<usize>`) fills its block (up to 512 bytes) with the next data and returns the
   * byte count; a count below the block size ends the upload (0 is valid).
   */
  template <typename Source>
  [[nodiscard]] reloco::local_task<std::size_t> put(net::ipv4_address server, reloco::string_view filename,
                                                    Source &source RELOCO_LIFETIMEBOUND) noexcept {
    if (busy_)
      co_await reloco::unexpected(reloco::error::busy);
    reset();
    const busy_guard guard{busy_};
    auto b = sock_.bind(0);
    if (!b)
      co_await reloco::unexpected(b.error());
    struct RELOCO_POINTER closer {
      udp_socket &s;
      explicit closer(udp_socket &sock RELOCO_LIFETIMEBOUND) noexcept : s(sock) {}
      ~closer() { s.close(); }
      closer(const closer &) = delete;
      closer &operator=(const closer &) = delete;
      closer(closer &&) = delete;
      closer &operator=(closer &&) = delete;
    } close_on_exit{sock_}; // the socket is reached through it from here on

    reloco::array<std::uint8_t, net::tftp_max_packet> tx{};
    reloco::array<std::uint8_t, net::tftp_max_packet + 8> rx{};
    reloco::array<std::uint8_t, net::tftp_block_size> blk{};
    auto req = net::build_tftp_request(net::tftp_wrq, filename, reloco::span<std::uint8_t>(tx));
    if (!req)
      co_await reloco::unexpected(req.error());
    std::size_t tx_len = *req;
    std::uint16_t block = 0; // block whose ACK we are waiting for (0 = the request)
    std::size_t block_len = 0;
    bool final_block = false;
    std::uint16_t peer_port = opts_.server_port;
    bool tid_known = false;
    unsigned retries = 0;

    co_await co_await close_on_exit.s.send_to(server, peer_port, reloco::span<const std::uint8_t>(tx.data(), tx_len));
    std::uint64_t deadline = now_ms(stack_.io()) + opts_.timeout_ms;
    for (;;) {
      auto r = co_await wait_datagram(close_on_exit.s, stack_, reloco::span<std::uint8_t>(rx), deadline);
      if (!r) {
        if (r.error() != reloco::error::timed_out || ++retries > opts_.max_retries)
          co_await reloco::unexpected(r.error());
        co_await co_await close_on_exit.s.send_to(server, peer_port,
                                                  reloco::span<const std::uint8_t>(tx.data(), tx_len));
        deadline = now_ms(stack_.io()) + opts_.timeout_ms;
        continue;
      }
      if (r->source != server || r->truncated || (tid_known && r->source_port != peer_port))
        continue;
      auto p = net::parse_tftp(reloco::span<const std::uint8_t>(rx.data(), r->size));
      if (!p)
        continue;
      if (p->opcode == net::tftp_error) {
        server_error_ = p->error_code;
        co_await reloco::unexpected(remote_error(p->error_code));
      }
      if (p->opcode != net::tftp_ack)
        continue;
      if (!tid_known) {
        if (p->block != 0)
          continue;
        peer_port = r->source_port;
        tid_known = true;
      }
      // Old or duplicate ACKs are ignored: answering them would duplicate DATA.
      if (p->block != block)
        continue;
      transferred_ += block_len;
      if (final_block)
        co_return transferred_;

      auto n = source(reloco::span<std::uint8_t>(blk));
      if (!n)
        co_await reloco::unexpected(n.error());
      block_len = *n < net::tftp_block_size ? *n : net::tftp_block_size;
      final_block = block_len < net::tftp_block_size;
      ++block;
      auto d = net::build_tftp_data(block, reloco::span<const std::uint8_t>(blk.data(), block_len),
                                    reloco::span<std::uint8_t>(tx));
      tx_len = *d;
      retries = 0;
      co_await co_await close_on_exit.s.send_to(server, peer_port, reloco::span<const std::uint8_t>(tx.data(), tx_len));
      deadline = now_ms(stack_.io()) + opts_.timeout_ms;
    }
  }

  /** @brief Uploads `src` as `filename`; completes with its size. */
  [[nodiscard]] reloco::local_task<std::size_t> put(net::ipv4_address server, reloco::string_view filename,
                                                    reloco::span<const std::uint8_t> src) noexcept {
    mem_source ms{src, 0};
    co_return co_await co_await put(server, filename, ms);
  }

private:
  struct RELOCO_POINTER mem_sink {
    reloco::span<std::uint8_t> dst;
    std::size_t used{};
    reloco::result<void> operator()(reloco::span<const std::uint8_t> b) noexcept {
      if (b.size() > dst.size() - used)
        return reloco::unexpected(reloco::error::out_of_range);
      dst.subspan(used, b.size()).copy_from(b);
      used += b.size();
      return {};
    }
  };

  struct RELOCO_POINTER mem_source {
    reloco::span<const std::uint8_t> src;
    std::size_t used{};
    reloco::result<std::size_t> operator()(reloco::span<std::uint8_t> b) noexcept {
      const std::size_t left = src.size() - used;
      const std::size_t n = left < b.size() ? left : b.size();
      b.first(n).copy_from(src.subspan(used, n));
      used += n;
      return n;
    }
  };

  struct RELOCO_POINTER busy_guard {
    bool &flag;
    explicit busy_guard(bool &f RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept : flag(f) {
      flag = true;
    }
    ~busy_guard() { flag = false; }
    busy_guard(const busy_guard &) = delete;
    busy_guard &operator=(const busy_guard &) = delete;
    busy_guard(busy_guard &&) = delete;
    busy_guard &operator=(busy_guard &&) = delete;
  };

  void reset() noexcept {
    server_error_ = 0;
    transferred_ = 0;
  }

  // The error a server's ERROR packet code maps to (the caller records the code in server_error_).
  static reloco::error remote_error(std::uint16_t code) noexcept {
    switch (code) {
    case 1:
      return reloco::error::not_found;
    case 2:
      return reloco::error::permission_denied;
    default:
      return reloco::error::invalid_state;
    }
  }

  // Awaits one datagram until `deadline_ms`; `error::timed_out` afterwards.
  // Static: the transfer lends the socket it holds, while its busy guard borrows this client.
  static reloco::local_task<udp_received> wait_datagram(udp_socket &sock RELOCO_LIFETIMEBOUND,
                                                        const udp_demux &stack RELOCO_LIFETIMEBOUND,
                                                        reloco::span<std::uint8_t> buf RELOCO_LIFETIMEBOUND,
                                                        std::uint64_t deadline_ms) noexcept {
    const std::uint64_t now = now_ms(stack.io());
    co_return co_await co_await sock.receive_from(buf, deadline_ms > now ? deadline_ms - now : 0);
  }

  const udp_demux &stack_;
  tftp_options opts_;
  udp_socket sock_;
  std::uint16_t server_error_ = 0;
  std::size_t transferred_ = 0;
  bool busy_ = false;
};

} // namespace structo::bootldr

#endif // RELOCO_HAS_COROUTINES
