// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file ymodem.hpp
 * @brief YMODEM (batch) serial file transfer: XMODEM-1K (`xmodem.hpp`) with the name and size of each file, so that
 * several files go in one transfer and none has padding at its end.
 *
 * ## Wire format
 *
 * Packets are those of XMODEM with CRC. Before each file, the receiver asks with `'C'` and gets block 0:
 *
 * ```
 * <name> NUL <size, decimal> [SP <time of the last change, octal seconds since 1970> ...] NUL...
 * ```
 *
 * It acknowledges that and sends `'C'` once more for the data, blocks 1 and on, until `EOT`. A block 0 without a name
 * ends the transfer.
 *
 * ## Engines and drivers
 *
 * As for XMODEM, @ref bootldr::ymodem_receiver and @ref bootldr::ymodem_sender touch neither a UART nor a clock, and
 * allocate nothing; `bootldr::receive_files` and `bootldr::send_files` run them over a `hw::uart_ref`.
 *
 * @warning The sender chooses the names. They may be `../../boot/kernel`: check a name before it becomes a path.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <structo/bootldr/xmodem.hpp>
#include <structo/hw/uart_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo {
namespace bootldr {

/** @brief What the sender says about a file. */
struct RELOCO_POINTER ymodem_file {
  string_view name;             ///< Up to 1023 bytes, never empty.
  optional<std::uint64_t> size; ///< Without it, the data ends with padding (`SUB`), as with XMODEM.
  std::uint64_t modified = 0;   ///< Seconds since 1970; 0 if unknown.
};

/** @brief What a step of the receiver produced. */
enum class ymodem_event : std::uint8_t {
  none,      ///< Nothing for the caller to act on besides `reply()`.
  file,      ///< A file begins: `file()`.
  block,     ///< More of its data: `block()`.
  file_end,  ///< It is complete.
  done,      ///< There are no more files.
  cancelled, ///< The peer sent CAN.
  failed,    ///< Retries exhausted or protocol violation; CAN is queued for sending.
};

/**
 * @brief Byte-driven YMODEM receiver.
 *
 * @code
 * structo::bootldr::ymodem_receiver rx;
 * send(rx.start());
 * for (;;) {
 *   auto ev = have_byte ? rx.on_byte(b) : rx.on_timeout();
 *   if (ev == ymodem_event::file) open(rx.file().name, rx.file().size); // both valid until the next on_byte()
 *   if (ev == ymodem_event::block) write(rx.block());
 *   if (ev == ymodem_event::file_end) close();
 *   send(rx.reply());                                                   // may be empty
 *   if (ev == ymodem_event::done || ev == ymodem_event::failed || ev == ymodem_event::cancelled) break;
 * }
 * @endcode
 */
class ymodem_receiver {
public:
  /** @brief Of @p cfg, only `max_retries` counts. */
  explicit ymodem_receiver(const xmodem_config &cfg = {}) noexcept : rx_(with_crc(cfg)) { rx_.restart(0); }

  /** @brief Reply that opens the transfer. */
  [[nodiscard]] span<const std::uint8_t> start() & noexcept RELOCO_LIFETIMEBOUND {
    answer(xmodem_ctl::crc_request);
    return reply();
  }

  /** @brief Consume one received byte. */
  ymodem_event on_byte(std::uint8_t b) noexcept {
    reply_len_ = 0;
    if (stage_ == stage::finished)
      return ymodem_event::none;
    const xmodem_event ev = rx_.on_byte(b);
    return act(ev);
  }
  /** @brief The peer was silent for too long: asks again. Fails after `max_retries` in a row. */
  ymodem_event on_timeout() noexcept {
    reply_len_ = 0;
    if (stage_ == stage::finished)
      return ymodem_event::none;
    const xmodem_event ev = rx_.on_timeout();
    return act(ev);
  }
  /** @brief Gives up, for example because there is no room: `reply()` tells the sender. */
  void cancel() noexcept {
    stage_ = stage::finished;
    answer(xmodem_ctl::can, xmodem_ctl::can);
  }

  /** @brief Up to 2 bytes to transmit back to the sender after the last call. */
  [[nodiscard]] span<const std::uint8_t> reply() const & noexcept RELOCO_LIFETIMEBOUND {
    return span<const std::uint8_t>(reply_.data(), reply_.size()).first(reply_len_);
  }
  [[nodiscard]] span<const std::uint8_t> reply() const && = delete;

  /** @brief The file signalled by `ymodem_event::file`; valid until the next `on_byte`. */
  [[nodiscard]] ymodem_file file() const & noexcept RELOCO_LIFETIMEBOUND {
    const span<const std::uint8_t> name = rx_.block().first(name_len_);
    RELOCO_UNSAFE("characters may alias any bytes") {
      return {string_view(reinterpret_cast<const char *>(name.data()), name.size()), size_, modified_};
    }
  }
  [[nodiscard]] ymodem_file file() const && = delete;

  /** @brief Data signalled by `ymodem_event::block`, without padding; valid until the next `on_byte`. */
  [[nodiscard]] span<const std::uint8_t> block() const & noexcept RELOCO_LIFETIMEBOUND {
    return rx_.block().first(block_len_);
  }
  [[nodiscard]] span<const std::uint8_t> block() const && = delete;

  /** @brief Complete files so far. */
  [[nodiscard]] std::uint32_t files_received() const noexcept { return files_; }

private:
  enum class stage : std::uint8_t { header, data, finished };

  [[nodiscard]] static xmodem_config with_crc(xmodem_config cfg) noexcept {
    cfg.use_crc = true;
    cfg.crc_fallback_after = 0;
    return cfg;
  }
  void answer(std::uint8_t b) noexcept {
    reply_[0] = b;
    reply_len_ = 1;
  }
  void answer(std::uint8_t a, std::uint8_t b) noexcept {
    reply_[0] = a;
    reply_[1] = b;
    reply_len_ = 2;
  }

  /** @brief What a step of the XMODEM engine means here. */
  ymodem_event act(xmodem_event ev) noexcept {
    switch (ev) {
    case xmodem_event::cancelled:
      stage_ = stage::finished;
      return ymodem_event::cancelled;
    case xmodem_event::failed:
      return fail();
    case xmodem_event::done:
      return on_eot();
    case xmodem_event::block:
      ended_ = false;
      return stage_ == stage::header ? on_header() : on_data();
    default:
      break;
    }
    if (const auto r = rx_.reply(); !r.empty())
      answer(r[0]);
    // A repeated block 0: the sender has missed the request for the data too.
    if (stage_ == stage::data && !begun_ && reply_len_ == 1 && reply_[0] == xmodem_ctl::ack)
      answer(xmodem_ctl::ack, xmodem_ctl::crc_request);
    return ymodem_event::none;
  }

  ymodem_event on_header() noexcept {
    const span<const std::uint8_t> all = rx_.block();
    name_len_ = 0;
    while (name_len_ < all.size() && all[name_len_] != 0)
      ++name_len_;
    if (name_len_ == all.size())
      return fail();
    if (name_len_ == 0) {
      stage_ = stage::finished;
      answer(xmodem_ctl::ack);
      return ymodem_event::done;
    }
    span<const std::uint8_t> rest = all.subspan(name_len_ + 1);
    size_ = number(rest, 10);
    modified_ = 0;
    if (size_ && !rest.empty() && rest[0] == ' ') {
      rest = rest.subspan(1);
      modified_ = number(rest, 8).value_or(0);
    }
    received_ = 0;
    begun_ = false;
    ended_ = false;
    stage_ = stage::data;
    rx_.restart(1);
    answer(xmodem_ctl::ack, xmodem_ctl::crc_request);
    return ymodem_event::file;
  }

  ymodem_event on_data() noexcept {
    begun_ = true;
    answer(xmodem_ctl::ack);
    block_len_ = rx_.block().size();
    if (size_ && *size_ - received_ < block_len_)
      block_len_ = static_cast<std::size_t>(*size_ - received_);
    received_ += block_len_;
    return block_len_ == 0 ? ymodem_event::none : ymodem_event::block;
  }

  ymodem_event on_eot() noexcept {
    if (stage_ == stage::header) { // sent again, as our answer was lost
      rx_.restart(0);
      answer(xmodem_ctl::ack, xmodem_ctl::crc_request);
      return ymodem_event::none;
    }
    const bool complete = size_ && received_ == *size_;
    if (!complete && !ended_) { // a disturbed line can make one: only believe it twice
      ended_ = true;
      rx_.state_ = xmodem_receiver::state::header;
      answer(xmodem_ctl::nak);
      return ymodem_event::none;
    }
    if (size_ && !complete)
      return fail();
    ++files_;
    stage_ = stage::header;
    rx_.restart(0);
    answer(xmodem_ctl::ack, xmodem_ctl::crc_request);
    return ymodem_event::file_end;
  }

  ymodem_event fail() noexcept {
    cancel();
    return ymodem_event::failed;
  }

  /** @brief Takes the number that @p text begins with; none if there is none, or it is too large. */
  [[nodiscard]] static optional<std::uint64_t> number(span<const std::uint8_t> &text, unsigned base) noexcept {
    std::uint64_t value = 0;
    std::size_t n = 0;
    for (; n < text.size() && text[n] >= '0' && text[n] - unsigned{'0'} < base; ++n) {
      const unsigned digit = text[n] - unsigned{'0'};
      if (value > (UINT64_MAX - digit) / base)
        return nullopt;
      value = value * base + digit;
    }
    text = text.subspan(n);
    return n == 0 ? optional<std::uint64_t>() : optional<std::uint64_t>(value);
  }

  xmodem_receiver rx_;
  stage stage_ = stage::header;
  bool begun_ = false; // the file has data
  bool ended_ = false; // one EOT has come
  array<std::uint8_t, 2> reply_{};
  std::size_t reply_len_ = 0;
  std::size_t name_len_ = 0;
  std::size_t block_len_ = 0;
  optional<std::uint64_t> size_{};
  std::uint64_t modified_ = 0;
  std::uint64_t received_ = 0;
  std::uint32_t files_ = 0;
};

/** @brief A file to send. */
struct RELOCO_POINTER ymodem_source {
  string_view name; ///< At most 80 bytes, without NUL.
  span<const std::uint8_t> data;
  std::uint64_t modified = 0; ///< Seconds since 1970; 0 if unknown.
};

/**
 * @brief Byte-driven YMODEM sender of files that are in memory; used like @ref xmodem_sender.
 *
 * @code
 * const reloco::array<structo::bootldr::ymodem_source, 2> files{{{"a.txt", a}, {"b.bin", b}}};
 * structo::bootldr::ymodem_sender tx(files.as_span());                    // files and their data must outlive tx
 * @endcode
 */
class RELOCO_POINTER ymodem_sender {
public:
  explicit ymodem_sender(span<const ymodem_source> files RELOCO_LIFETIMEBOUND, const xmodem_config &cfg = {}) noexcept
      : max_retries_(cfg.max_retries), files_(files), tx_({}, cfg) {}

  /** @brief Consume the receiver's response byte. */
  xmodem_event on_byte(std::uint8_t b) noexcept {
    if (stage_ == stage::data)
      return pass(b);
    if (stage_ != stage::finished && b == xmodem_ctl::can) {
      stage_ = stage::finished;
      return xmodem_event::cancelled;
    }
    switch (stage_) {
    case stage::wait_start:
      return b == xmodem_ctl::crc_request ? announce() : xmodem_event::none;
    case stage::wait_ack:
      if (b == xmodem_ctl::nak)
        return retry();
      if (b != xmodem_ctl::ack)
        return xmodem_event::none;
      errors_ = 0;
      if (at_ == files_.size())
        return finish();
      stage_ = stage::wait_data;
      return xmodem_event::none;
    case stage::wait_data:
      if (b != xmodem_ctl::crc_request)
        return xmodem_event::none;
      tx_.restart(files_[at_].data);
      stage_ = stage::data;
      return pass(b);
    default:
      return xmodem_event::none;
    }
  }

  /** @brief No response in time: sends again what was sent last, if there is an answer to it. */
  xmodem_event on_timeout() noexcept {
    switch (stage_) {
    case stage::data: {
      const xmodem_event ev = tx_.on_timeout();
      return on_data(ev);
    }
    case stage::wait_ack:
      return retry();
    case stage::wait_start:
    case stage::wait_data: // the receiver asks again; at first it may come late
      return ++errors_ > max_retries_ * 6 ? fail() : xmodem_event::none;
    default:
      return xmodem_event::none;
    }
  }

  /** @brief Bytes to put on the wire after a `transmit` or `failed` event. */
  [[nodiscard]] span<const std::uint8_t> packet() const & noexcept RELOCO_LIFETIMEBOUND { return tx_.packet(); }
  [[nodiscard]] span<const std::uint8_t> packet() const && = delete;

  /** @brief Files that the receiver has acknowledged whole. */
  [[nodiscard]] std::size_t files_sent() const noexcept { return at_; }

private:
  enum class stage : std::uint8_t { wait_start, wait_ack, wait_data, data, finished };

  xmodem_event pass(std::uint8_t b) noexcept {
    const xmodem_event ev = tx_.on_byte(b);
    return on_data(ev);
  }
  xmodem_event on_data(xmodem_event ev) noexcept {
    if (ev == xmodem_event::done) {
      ++at_;
      errors_ = 0;
      stage_ = stage::wait_start;
      return xmodem_event::none;
    }
    if (ev == xmodem_event::cancelled || ev == xmodem_event::failed)
      stage_ = stage::finished;
    return ev;
  }

  /** @brief Block 0: the next file, or that there is none. */
  xmodem_event announce() noexcept {
    const span<std::uint8_t> frame(tx_.pkt_.data(), tx_.pkt_.size());
    frame[0] = xmodem_ctl::soh;
    frame[1] = 0;
    frame[2] = 0xFF;
    const span<std::uint8_t> data = frame.subspan(3, xmodem_small_block);
    for (std::uint8_t &b : data)
      b = 0;
    if (at_ != files_.size()) {
      const ymodem_source &f = files_[at_];
      if (f.name.empty() || f.name.size() > 80 || f.name.contains('\0'))
        return fail();
      std::size_t n = 0;
      for (const char c : f.name)
        data[n++] = static_cast<std::uint8_t>(c);
      ++n;
      n = put(data, n, f.data.size(), 10); // 80 + 1 + 20 + 1 + 22 bytes at most
      data[n++] = ' ';
      (void)put(data, n, f.modified, 8);
    }
    tx_.crc_ = true;
    tx_.seal(xmodem_small_block);
    stage_ = stage::wait_ack;
    return xmodem_event::transmit;
  }
  [[nodiscard]] static std::size_t put(span<std::uint8_t> out, std::size_t at, std::uint64_t value,
                                       unsigned base) noexcept {
    std::size_t digits = 1;
    for (std::uint64_t v = value / base; v != 0; v /= base)
      ++digits;
    for (std::size_t i = digits; i-- != 0; value /= base)
      out[at + i] = static_cast<std::uint8_t>('0' + value % base);
    return at + digits;
  }

  xmodem_event retry() noexcept {
    if (++errors_ <= max_retries_)
      return xmodem_event::transmit; // packet() still holds the last packet
    // Every file has arrived; if the answer to the goodbye is lost, the receiver is gone.
    return at_ == files_.size() ? finish() : fail();
  }
  xmodem_event finish() noexcept {
    stage_ = stage::finished;
    return xmodem_event::done;
  }
  xmodem_event fail() noexcept {
    stage_ = stage::finished;
    return tx_.fail();
  }

  std::uint32_t max_retries_;
  span<const ymodem_source> files_;
  xmodem_sender tx_;
  stage stage_ = stage::wait_start;
  std::size_t at_ = 0;
  std::uint32_t errors_ = 0;
};

/**
 * @brief Receives files over @p uart until the sender has no more.
 *
 * @param into  Has `bool begin(const ymodem_file &)`, `bool data(span<const std::uint8_t>)` and `bool end()`, all
 *              `noexcept`. If one returns `false`, the sender is told to stop.
 * @param cfg   Only `max_retries` counts.
 * @param spins Per-byte `get_byte` spin budget; expiry counts as one protocol timeout.
 * @return Number of files; `error::capacity_exceeded` if @p into has refused something, `error::operation_canceled` if
 *         the sender cancelled, `error::io_error` on retry exhaustion or a sequence error, or a UART error.
 */
template <typename Files>
[[nodiscard]] result<std::uint32_t> receive_files(const hw::uart_ref &uart, Files &into, const xmodem_config &cfg = {},
                                                  std::uint32_t spins = hw::uart_ref::default_max_spins) noexcept {
  ymodem_receiver rx(cfg);
  if (auto r = uart.write(rx.start()); !r)
    return reloco::unexpected(r.error());
  for (;;) {
    ymodem_event ev = {};
    auto byte = uart.get_byte(spins);
    if (byte)
      ev = rx.on_byte(byte.value());
    else if (byte.error() == error::timed_out)
      ev = rx.on_timeout();
    else
      return reloco::unexpected(byte.error());

    const bool taken = ev == ymodem_event::file       ? into.begin(rx.file())
                       : ev == ymodem_event::block    ? into.data(rx.block())
                       : ev == ymodem_event::file_end ? into.end()
                                                      : true;
    if (!taken)
      rx.cancel();
    if (auto r = uart.write(rx.reply()); !r)
      return reloco::unexpected(r.error());
    if (!taken)
      return reloco::unexpected(error::capacity_exceeded);
    if (ev == ymodem_event::done)
      return rx.files_received();
    if (ev == ymodem_event::cancelled)
      return reloco::unexpected(error::operation_canceled);
    if (ev == ymodem_event::failed)
      return reloco::unexpected(error::io_error);
  }
}

/**
 * @brief Sends @p files over @p uart. What has arrived before a packet goes out is dropped: it answers an earlier one.
 * @return `{}` on success; `error::operation_canceled` if the receiver cancelled, `error::io_error` on retry
 *         exhaustion or a name that does not fit, or a UART error.
 */
[[nodiscard]] inline result<void> send_files(const hw::uart_ref &uart, span<const ymodem_source> files,
                                             const xmodem_config &cfg = {},
                                             std::uint32_t spins = hw::uart_ref::default_max_spins) noexcept {
  ymodem_sender tx(files, cfg);
  for (;;) {
    xmodem_event ev = {};
    auto byte = uart.get_byte(spins);
    if (byte)
      ev = tx.on_byte(byte.value());
    else if (byte.error() == error::timed_out)
      ev = tx.on_timeout();
    else
      return reloco::unexpected(byte.error());

    if (ev == xmodem_event::transmit) {
      while (uart.try_get_byte()) {
      }
    }
    if (ev == xmodem_event::transmit || ev == xmodem_event::failed) {
      if (const auto r = uart.write(tx.packet()); !r)
        return r;
    }
    if (ev == xmodem_event::done)
      return {};
    if (ev == xmodem_event::cancelled)
      return reloco::unexpected(error::operation_canceled);
    if (ev == xmodem_event::failed)
      return reloco::unexpected(error::io_error);
  }
}

} // namespace bootldr
} // namespace structo
