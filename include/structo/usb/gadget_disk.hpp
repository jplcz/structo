// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gadget_disk.hpp
 * @brief `structo::usb::usb_disk_function`: any `hw::block_device_ref` as a USB disk (mass storage, bulk-only, SCSI),
 * for a `usb_gadget`. C++20 only.
 *
 * @code
 * reloco::array<std::uint8_t, 16384> buffer; // a multiple of the block size and of 512; more is faster
 * structo::usb::usb_disk_function disk(blocks, buffer.as_span());
 * (void)gadget.add(disk);
 * // tasks on the reactor: gadget.run(), disk.run()
 * @endcode
 *
 * The host keeps file system state of its own, so the board must not use the same disk while the host does: from
 * `usb_gadget::configured()` until `ejected()`. Reads and writes are synchronous calls to the block device. Blocks of
 * up to 4096 bytes. A device that is not available answers "no medium".
 */

#include "../hw/block_device_ref.hpp"
#include "gadget.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/cell.hpp>
#include <reloco/endian.hpp>
#include <reloco/int_ops.hpp>

namespace structo::usb {

class RELOCO_POINTER usb_disk_function {
public:
  /** @param product shown by the host, up to 16 characters. */
  usb_disk_function(hw::block_device_ref disk RELOCO_LIFETIMEBOUND,
                    reloco::span<std::uint8_t> buffer RELOCO_LIFETIMEBOUND,
                    reloco::string_view product RELOCO_LIFETIMEBOUND = "Disk", bool removable = true) noexcept
      : disk_(disk), buffer_(buffer), product_(product), removable_(removable) {}
  usb_disk_function(const usb_disk_function &) = delete;
  usb_disk_function &operator=(const usb_disk_function &) = delete;

  /** @brief The host has ejected the disk and written everything. `insert()` offers it again. */
  [[nodiscard]] bool ejected() const noexcept { return ejected_.get(); }
  void insert() const noexcept {
    if (ejected_.replace(false))
      attention_.set(true);
  }

  /** @brief Serves the host until `stop()`, through every disconnection. Errors: `invalid_argument` if the buffer does
   * not fit the disk's blocks. */
  [[nodiscard]] reloco::local_task<void> run() const noexcept {
    const std::size_t block = disk_.block_size();
    if (block == 0 || block > 4096 || buffer_.size() < 512 || buffer_.size() % 512 != 0 || buffer_.size() % block != 0)
      co_await reloco::unexpected(reloco::error::invalid_argument);
    while (!stopped_.get()) {
      if (!up_.get())
        co_await kick_.wait();
      else if (!co_await command())
        up_.set(false); // until the host configures the device again
    }
  }
  /** @brief Ends `run()`. Stop the gadget first: that ends the transfer it may be waiting for. */
  void stop() const noexcept {
    stopped_.set(true);
    kick_.notify();
  }

  // ---- a function of a usb_gadget ----

  reloco::result<void> describe(descriptor_writer &w) const noexcept {
    w.interface(usb_class::mass_storage, 0x06, 0x50);
    w.bulk(hw::usb_direction::in);
    w.bulk(hw::usb_direction::out);
    return w.status();
  }
  void enable(const hw::usb_device_controller_ref &c RELOCO_LIFETIME_CAPTURE_BY_THIS,
              const function_pipes &pipes) const noexcept {
    ctrl_.set(c);
    in_.set(pipes[0]);
    out_.set(pipes[1]);
    sense_.set(0);
    up_.set(true);
    kick_.notify();
  }
  void disable() const noexcept { up_.set(false); }
  reloco::result<std::size_t> control(const hw::usb_setup_packet &s, reloco::span<std::uint8_t> data) const noexcept {
    if (s.request == 0xFE && s.device_to_host() && !data.empty()) { // GET MAX LUN
      data[0] = 0;
      return std::size_t{1};
    }
    if (s.request == 0xFF && !s.device_to_host()) // RESET: the host clears the halts next, then sends a command
      return std::size_t{0};
    return reloco::unexpected(reloco::error::unsupported_operation);
  }

private:
  // Sense key << 16 | additional code << 8 | qualifier.
  static constexpr std::uint32_t no_medium = 0x02'3A00;
  static constexpr std::uint32_t read_error = 0x03'1100;
  static constexpr std::uint32_t write_error = 0x03'0C00;
  static constexpr std::uint32_t bad_command = 0x05'2000;
  static constexpr std::uint32_t bad_address = 0x05'2100;
  static constexpr std::uint32_t bad_field = 0x05'2400;
  static constexpr std::uint32_t medium_changed = 0x06'2800;
  static constexpr std::uint32_t write_protected = 0x07'2700;

  /** One command: what the host asked for and how far it got. */
  struct request_state {
    std::uint32_t tag = 0;
    std::uint32_t expected = 0; ///< Data bytes the host will move.
    std::uint32_t moved = 0;
    bool to_host = false;
    bool phase_error = false; ///< The host expects less than the command needs, or the other direction.
    reloco::array<std::uint8_t, 16> cdb{};
  };

  template <typename T> [[nodiscard]] static T be(const reloco::array<std::uint8_t, 16> &b, std::size_t at) noexcept {
    T v = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
      v = static_cast<T>((v << 8) | b[at + i]);
    return v;
  }
  [[nodiscard]] std::uint32_t le32(std::size_t at) const noexcept {
    return std::uint32_t{buffer_[at]} | (std::uint32_t{buffer_[at + 1]} << 8) | (std::uint32_t{buffer_[at + 2]} << 16) |
           (std::uint32_t{buffer_[at + 3]} << 24);
  }
  void put_le32(std::size_t at, std::uint32_t v) const noexcept {
    for (std::size_t i = 0; i < 4; ++i)
      buffer_[at + i] = static_cast<std::uint8_t>(v >> (8 * i));
  }
  void put_be32(std::size_t at, std::uint32_t v) const noexcept {
    for (std::size_t i = 0; i < 4; ++i)
      buffer_[at + i] = static_cast<std::uint8_t>(v >> (24 - 8 * i));
  }

  /** Receives a command, does it and reports. An error means that the endpoints no longer work. */
  [[nodiscard]] reloco::local_task<void> command() const noexcept {
    const hw::usb_device_controller_ref c = ctrl_.get();
    const std::size_t got = co_await (co_await c.out(out_.get(), buffer_.first(out_.get().max_packet))).to_result();
    if (got != 31 || le32(0) != 0x4342'5355 || (buffer_[13] & 0x0F) != 0 || buffer_[14] == 0 || buffer_[14] > 16) {
      // Not a command: refuse everything until the host resets the interface.
      c.set_halt(in_.get(), true);
      c.set_halt(out_.get(), true);
      co_return;
    }
    request_state q;
    q.tag = le32(4);
    q.expected = le32(8);
    q.to_host = (buffer_[12] & 0x80) != 0;
    for (std::size_t i = 0; i < q.cdb.size(); ++i)
      q.cdb[i] = buffer_[15 + i];

    std::uint32_t sense = 0;
    const std::uint8_t op = q.cdb[0];
    if (op != 0x12 && attention_.replace(false)) { // told once, to the first command that may fail
      if (op == 0x03)
        sense_.set(medium_changed);
      else
        sense = medium_changed;
    }
    if (sense != 0) {
      // refused above
    } else if (op == 0x28 || op == 0x88) {
      sense = co_await co_await read(q);
    } else if (op == 0x2A || op == 0x8A) {
      sense = co_await co_await write(q);
    } else {
      const auto n = answer(q.cdb);
      if (!n) {
        sense = fault_.get();
      } else if (*n != 0) {
        const std::size_t size = *n < q.expected ? *n : q.expected;
        if (!q.to_host && q.expected != 0)
          q.phase_error = true;
        else if (size != 0)
          q.moved = static_cast<std::uint32_t>(co_await (co_await c.in(in_.get(), buffer_.first(size))).to_result());
      }
    }
    if (op != 0x12 || sense != 0)
      sense_.set(sense);

    // The host waits for the rest of the data: a short packet has told it that there is none, or a halt does.
    if (q.moved < q.expected) {
      if (!q.to_host)
        c.set_halt(out_.get(), true);
      else if (q.moved % in_.get().max_packet == 0)
        c.set_halt(in_.get(), true);
    }
    put_le32(0, 0x5342'5355);
    put_le32(4, q.tag);
    put_le32(8, q.expected - q.moved);
    buffer_[12] = q.phase_error ? 2 : sense != 0 ? 1 : 0;
    co_await (co_await c.in(in_.get(), buffer_.first(13))).to_result();
  }

  /** Where READ and WRITE go; a sense code if they cannot. */
  struct extent {
    std::uint64_t lba = 0;
    std::uint32_t blocks = 0;
    std::uint32_t sense = 0;
  };
  [[nodiscard]] extent extent_of(request_state &q, bool to_host) const noexcept {
    const bool wide = q.cdb[0] >= 0x80;
    extent e;
    e.lba = wide ? be<std::uint64_t>(q.cdb, 2) : be<std::uint32_t>(q.cdb, 2);
    e.blocks = wide ? be<std::uint32_t>(q.cdb, 10) : be<std::uint16_t>(q.cdb, 7);
    if (!present())
      e.sense = no_medium;
    else if (e.lba > disk_.block_count() || e.blocks > disk_.block_count() - e.lba)
      e.sense = bad_address;
    else if (e.blocks != 0 && (q.to_host != to_host ||
                               reloco::saturating_product(std::uint64_t{e.blocks}, disk_.block_size()) > q.expected)) {
      q.phase_error = true;
      e.blocks = 0;
    }
    return e;
  }

  [[nodiscard]] reloco::local_task<std::uint32_t> read(request_state &q) const noexcept {
    const hw::usb_device_controller_ref c = ctrl_.get();
    const std::size_t block = disk_.block_size();
    extent e = extent_of(q, true);
    while (e.sense == 0 && e.blocks != 0) {
      const std::size_t room = buffer_.size() / block;
      const std::size_t n = e.blocks < room ? e.blocks : room;
      const auto data = buffer_.first(n * block);
      if (!disk_.try_read_blocks(e.lba, data.as_writable_bytes()))
        co_return read_error;
      q.moved += static_cast<std::uint32_t>(
          co_await (co_await c.in(in_.get(), reloco::span<const std::uint8_t>(data))).to_result());
      e.lba += n;
      e.blocks -= static_cast<std::uint32_t>(n);
    }
    co_return e.sense;
  }

  [[nodiscard]] reloco::local_task<std::uint32_t> write(request_state &q) const noexcept {
    const hw::usb_device_controller_ref c = ctrl_.get();
    const std::size_t block = disk_.block_size();
    extent e = extent_of(q, false);
    if (e.sense == 0 && disk_.is_read_only())
      co_return write_protected;
    while (e.sense == 0 && e.blocks != 0) {
      const std::size_t room = buffer_.size() / block;
      const std::size_t n = e.blocks < room ? e.blocks : room;
      const auto data = buffer_.first(n * block);
      const std::size_t got = co_await (co_await c.out(out_.get(), data)).to_result();
      q.moved += static_cast<std::uint32_t>(got);
      if (got != data.size() || !disk_.try_write_blocks(e.lba, data.as_bytes()))
        co_return write_error;
      e.lba += n;
      e.blocks -= static_cast<std::uint32_t>(n);
    }
    co_return e.sense;
  }

  [[nodiscard]] bool present() const noexcept { return !ejected_.get() && disk_.is_available(); }
  [[nodiscard]] reloco::result<std::size_t> refuse(std::uint32_t sense) const noexcept {
    fault_.set(sense);
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  void clear(std::size_t n) const noexcept {
    for (std::size_t i = 0; i < n; ++i)
      buffer_[i] = 0;
  }
  void text(std::size_t at, std::size_t width, reloco::string_view s) const noexcept {
    for (std::size_t i = 0; i < width; ++i)
      buffer_[at + i] = static_cast<std::uint8_t>(i < s.size() ? s[i] : ' ');
  }

  /** Commands other than reads and writes: writes the answer into the buffer. */
  [[nodiscard]] reloco::result<std::size_t> answer(const reloco::array<std::uint8_t, 16> &cdb) const noexcept {
    const auto limit = [](std::size_t n, std::size_t allowed) noexcept { return n < allowed ? n : allowed; };
    switch (cdb[0]) {
    case 0x00: // TEST UNIT READY
      if (!present())
        return refuse(no_medium);
      return std::size_t{0};
    case 0x03: { // REQUEST SENSE
      const std::uint32_t s = sense_.get();
      clear(18);
      buffer_[0] = 0x70;
      buffer_[2] = static_cast<std::uint8_t>(s >> 16);
      buffer_[7] = 10;
      buffer_[12] = static_cast<std::uint8_t>(s >> 8);
      buffer_[13] = static_cast<std::uint8_t>(s);
      return limit(18, cdb[4]);
    }
    case 0x12: // INQUIRY; no vital product data pages
      if ((cdb[1] & 1) != 0)
        return refuse(bad_field);
      clear(36);
      buffer_[1] = removable_ ? 0x80 : 0;
      buffer_[2] = 4; // SPC-2
      buffer_[3] = 2;
      buffer_[4] = 31;
      text(8, 8, "structo");
      text(16, 16, product_);
      text(32, 4, "1.00");
      return limit(36, be<std::uint16_t>(cdb, 3));
    case 0x1A: // MODE SENSE (6) and (10): the header, which says whether the disk is write protected
      clear(4);
      buffer_[0] = 3;
      buffer_[2] = disk_.is_read_only() ? 0x80 : 0;
      return limit(4, cdb[4]);
    case 0x5A:
      clear(8);
      buffer_[1] = 6;
      buffer_[3] = disk_.is_read_only() ? 0x80 : 0;
      return limit(8, be<std::uint16_t>(cdb, 7));
    case 0x1B: // START STOP UNIT
      if ((cdb[4] & 3) == 2 && removable_) {
        if (!disk_.try_flush())
          return refuse(write_error);
        ejected_.set(true);
      }
      return std::size_t{0};
    case 0x1E: // PREVENT ALLOW MEDIUM REMOVAL
    case 0x2F: // VERIFY
      return std::size_t{0};
    case 0x35: // SYNCHRONIZE CACHE
    case 0x91:
      if (!disk_.try_flush())
        return refuse(write_error);
      return std::size_t{0};
    case 0x23: { // READ FORMAT CAPACITIES
      const std::uint64_t n = disk_.block_count();
      clear(12);
      buffer_[3] = 8;
      put_be32(4, n > 0xFFFF'FFFF ? 0xFFFF'FFFF : static_cast<std::uint32_t>(n));
      put_be32(8, static_cast<std::uint32_t>(disk_.block_size()));
      buffer_[8] = present() ? 2 : 3;
      return limit(12, be<std::uint16_t>(cdb, 7));
    }
    case 0x25: { // READ CAPACITY (10)
      if (!present())
        return refuse(no_medium);
      const std::uint64_t last = disk_.block_count() - 1;
      put_be32(0, last > 0xFFFF'FFFF ? 0xFFFF'FFFF : static_cast<std::uint32_t>(last));
      put_be32(4, static_cast<std::uint32_t>(disk_.block_size()));
      return std::size_t{8};
    }
    case 0x9E: { // READ CAPACITY (16)
      if ((cdb[1] & 0x1F) != 0x10)
        return refuse(bad_field);
      if (!present())
        return refuse(no_medium);
      const std::uint64_t last = disk_.block_count() - 1;
      clear(32);
      put_be32(0, static_cast<std::uint32_t>(last >> 32));
      put_be32(4, static_cast<std::uint32_t>(last));
      put_be32(8, static_cast<std::uint32_t>(disk_.block_size()));
      return limit(32, be<std::uint32_t>(cdb, 10));
    }
    default:
      return refuse(bad_command);
    }
  }

  hw::block_device_ref disk_;
  reloco::span<std::uint8_t> buffer_;
  reloco::string_view product_;
  bool removable_;
  reloco::cell<hw::usb_device_controller_ref> ctrl_{};
  reloco::cell<hw::usb_pipe> in_{};
  reloco::cell<hw::usb_pipe> out_{};
  reloco::cell<std::uint32_t> sense_{0}; ///< Of the last command that failed, until the host asks.
  reloco::cell<std::uint32_t> fault_{0};
  reloco::cell<bool> attention_{false}; ///< Another disk may be in since the last command.
  reloco::cell<bool> up_{false};
  reloco::cell<bool> stopped_{false};
  reloco::cell<bool> ejected_{false};
  event kick_;
};

} // namespace structo::usb

#endif // RELOCO_HAS_COROUTINES
