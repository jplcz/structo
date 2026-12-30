// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file ahci.hpp
 * @brief `structo::hw::ahci_controller<Env>` and `ahci_port<Env>`: a SATA driver for AHCI controllers, small enough for
 * a boot loader, and a `block_device_traits` backend for the disk or CD/DVD drive on each port.
 *
 * One command at a time on each port: `try_read_blocks` returns when the data is there. Transfers of any size are split
 * and bounce through one DMA buffer, so the caller's memory need not be DMA-capable. Each port in use has its own
 * `dma_region` of `ahci_port::dma_bytes()`.
 *
 * `Env` is a clock, a barrier and a pause, as for `nvme_controller`:
 *
 * @code
 * struct my_env {
 *   std::uint64_t now_ms() const noexcept; // any monotonic millisecond clock
 *   // Between memory the controller also uses and its registers, both ways (Arm: dsb sy; x86: mfence).
 *   void barrier() const noexcept;
 *   void relax() const noexcept; // while polling: a pause, or wait for the controller's interrupt
 * };
 *
 * structo::hw::ahci_controller<my_env> ahci(bar5, env); // BAR 5, bus mastering on
 * RELOCO_RETURN_IF_ERROR(ahci.start());
 * for (unsigned i = 0; i < 32; ++i) {
 *   if (!ahci.has_port(i)) continue;
 *   structo::hw::ahci_port<my_env> port(ahci, i, dma);
 *   if (port.start()) // `no_such_device`: nothing is connected
 *     use(structo::hw::block_device_ref(port));
 * }
 * @endcode
 *
 * Ports share nothing but the controller's registers, each its own: different threads can use different ports.
 *
 * After `error::timed_out`, or when the drive is unplugged, every call fails with `error::not_initialized` until
 * `ahci_port::start()`. Other errors leave the port usable.
 */

#include "block_device_ref.hpp"

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/error.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/dma_region.hpp>
#include <structo/io_address.hpp>
#include <structo/io_space_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

/** @brief AHCI registers (Serial ATA AHCI 1.3.1), ATA commands (ACS) and what drives say about themselves. */
namespace ahci {
inline constexpr std::uint64_t cap = 0x00;
inline constexpr std::uint64_t ghc = 0x04;
inline constexpr std::uint64_t is = 0x08;
inline constexpr std::uint64_t pi = 0x0C;
inline constexpr std::uint64_t cap2 = 0x24;
inline constexpr std::uint64_t bohc = 0x28;
/** @brief The registers of port n are at `port_base + n * port_stride`. */
inline constexpr std::uint64_t port_base = 0x100;
inline constexpr std::uint64_t port_stride = 0x80;
namespace port {
inline constexpr std::uint64_t clb = 0x00;
inline constexpr std::uint64_t fb = 0x08;
inline constexpr std::uint64_t is = 0x10;
inline constexpr std::uint64_t ie = 0x14;
inline constexpr std::uint64_t cmd = 0x18;
inline constexpr std::uint64_t tfd = 0x20;
inline constexpr std::uint64_t sig = 0x24;
inline constexpr std::uint64_t ssts = 0x28;
inline constexpr std::uint64_t sctl = 0x2C;
inline constexpr std::uint64_t serr = 0x30;
inline constexpr std::uint64_t ci = 0x38;
} // namespace port

inline constexpr std::uint32_t cap_64bit = 1u << 31;
inline constexpr std::uint32_t ghc_reset = 1u << 0;
inline constexpr std::uint32_t ghc_interrupts = 1u << 1;
inline constexpr std::uint32_t ghc_enable = 1u << 31;
inline constexpr std::uint32_t cap2_handoff = 1u << 0;
inline constexpr std::uint32_t bohc_firmware = 1u << 0;
inline constexpr std::uint32_t bohc_os = 1u << 1;
inline constexpr std::uint32_t bohc_firmware_busy = 1u << 4;
inline constexpr std::uint32_t cmd_start = 1u << 0;
inline constexpr std::uint32_t cmd_spin_up = 1u << 1;
inline constexpr std::uint32_t cmd_power_on = 1u << 2;
inline constexpr std::uint32_t cmd_receive = 1u << 4;
inline constexpr std::uint32_t cmd_receive_running = 1u << 14;
inline constexpr std::uint32_t cmd_running = 1u << 15;
inline constexpr std::uint32_t cmd_atapi = 1u << 24;
inline constexpr std::uint32_t cmd_link_active = 1u << 28;
/** @brief Interface, bus and task file errors: the port stops at them. */
inline constexpr std::uint32_t is_fatal = 0x7800'0000;
inline constexpr std::uint32_t is_done = 0x0000'0003; ///< The drive's answer has come.
inline constexpr std::uint32_t tfd_error = 1u << 0;
inline constexpr std::uint32_t tfd_data = 1u << 3;
inline constexpr std::uint32_t tfd_fault = 1u << 5;
inline constexpr std::uint32_t tfd_busy = 1u << 7;

inline constexpr std::uint32_t signature_disk = 0x0000'0101;
inline constexpr std::uint32_t signature_packet = 0xEB14'0101; ///< CD and DVD drives.

inline constexpr std::uint8_t ata_read_dma_ext = 0x25;
inline constexpr std::uint8_t ata_write_dma_ext = 0x35;
inline constexpr std::uint8_t ata_packet = 0xA0;
inline constexpr std::uint8_t ata_identify_packet = 0xA1;
inline constexpr std::uint8_t ata_read_dma = 0xC8;
inline constexpr std::uint8_t ata_write_dma = 0xCA;
inline constexpr std::uint8_t ata_flush = 0xE7;
inline constexpr std::uint8_t ata_flush_ext = 0xEA;
inline constexpr std::uint8_t ata_identify = 0xEC;

inline constexpr std::uint8_t scsi_test_unit_ready = 0x00;
inline constexpr std::uint8_t scsi_request_sense = 0x03;
inline constexpr std::uint8_t scsi_read_capacity = 0x25;
inline constexpr std::uint8_t scsi_read_12 = 0xA8;

/** @brief What a drive says about itself. */
struct drive_info {
  reloco::array<char, 20> serial{}; ///< Padded with spaces, not terminated.
  reloco::array<char, 40> model{};  ///< Padded with spaces, not terminated.
  std::uint64_t blocks = 0;
  std::uint32_t block_size = 512;
  bool optical = false;     ///< A CD or DVD drive: read-only, with blocks of 2048 bytes.
  bool rotating = true;     ///< False for one that says it is an SSD.
  bool write_cache = false; ///< Writes need a flush to be durable.
  bool lba48 = false;       ///< Takes commands with 48-bit addresses.
};
} // namespace ahci

template <typename Env, typename Space> class ahci_port;

/** @brief The part of an AHCI controller that its ports share. */
template <typename Env, typename Space = device_io_space> class RELOCO_POINTER ahci_controller {
public:
  static constexpr unsigned max_ports = 32;

  /** @param regs BAR 5 of a PCI controller. */
  ahci_controller(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND) noexcept
      : regs_(regs), env_(env) {}
  ahci_controller(const ahci_controller &) = delete;
  ahci_controller &operator=(const ahci_controller &) = delete;

  /** @brief Takes the controller over from the firmware and resets it: all ports have to be started after that.
   * `error::timed_out` if it does not come back, `error::io_error` if it is not there. */
  [[nodiscard]] reloco::result<void> start() noexcept {
    ports_ = 0;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t caps, get(ahci::cap));
    if (caps == 0xFFFF'FFFFu)
      return reloco::unexpected(reloco::error::io_error);
    RELOCO_RETURN_IF_ERROR(take_over());
    RELOCO_RETURN_IF_ERROR(put(ahci::ghc, ahci::ghc_enable));
    // Some controllers forget which ports they have.
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t implemented, get(ahci::pi));
    RELOCO_RETURN_IF_ERROR(put(ahci::ghc, ahci::ghc_enable | ahci::ghc_reset));
    RELOCO_RETURN_IF_ERROR(wait(ahci::ghc, ahci::ghc_reset, 0, 1000));
    RELOCO_RETURN_IF_ERROR(put(ahci::ghc, ahci::ghc_enable));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t after, get(ahci::pi));
    if (after == 0 && implemented != 0)
      RELOCO_RETURN_IF_ERROR(put(ahci::pi, implemented)); // writable once, for the firmware
    wide_ = (caps & ahci::cap_64bit) != 0;
    ports_ = after != 0 ? after : implemented;
    return {};
  }

  /** @brief Port @p i, from 0 to 31, exists. Whether something is connected to it, `ahci_port::start` says. */
  [[nodiscard]] bool has_port(unsigned i) const noexcept { return i < max_ports && ((ports_ >> i) & 1) != 0; }

  /** @brief For the handler of an interrupt that stays pending (one without MSI): silences the controller. The port
   * that waits looks what there is, and lets it speak again. */
  void silence() const noexcept { (void)put(ahci::ghc, ahci::ghc_enable); }

private:
  friend class ahci_port<Env, Space>;

  /** From the firmware, which may still use it (AHCI 10.6). */
  [[nodiscard]] reloco::result<void> take_over() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t caps, get(ahci::cap2));
    if ((caps & ahci::cap2_handoff) == 0)
      return {};
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t owner, get(ahci::bohc));
    if ((owner & ahci::bohc_firmware) == 0)
      return {};
    RELOCO_RETURN_IF_ERROR(put(ahci::bohc, owner | ahci::bohc_os));
    const auto left = wait(ahci::bohc, ahci::bohc_firmware, 0, 25);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t now, get(ahci::bohc));
    if (!left && (now & ahci::bohc_firmware_busy) != 0)
      (void)wait(ahci::bohc, ahci::bohc_firmware_busy, 0, 2000);
    return {}; // one that does not answer is dead: the reset takes the controller from it
  }

  [[nodiscard]] reloco::result<void> wait(std::uint64_t reg, std::uint32_t mask, std::uint32_t want,
                                          std::uint32_t ms) const noexcept {
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, get(reg));
      if ((v & mask) == want)
        return {};
      if (env_.now_ms() - start > ms)
        return reloco::unexpected(reloco::error::timed_out);
    }
  }
  [[nodiscard]] reloco::result<std::uint32_t> get(std::uint64_t reg) const noexcept {
    return regs_.read(io_address<std::uint32_t, Space>{reg});
  }
  [[nodiscard]] reloco::result<void> put(std::uint64_t reg, std::uint32_t v) const noexcept {
    return regs_.write(io_address<std::uint32_t, Space>{reg}, v);
  }

  io_space_ref<Space> regs_;
  const Env &env_;
  std::uint32_t ports_ = 0;
  bool wide_ = false; ///< Takes 64-bit addresses.
};

struct ahci_options {
  std::uint32_t command_timeout_ms = 30'000;
  std::uint32_t link_timeout_ms = 1000;    ///< For a drive to show up on the cable.
  std::uint32_t ready_timeout_ms = 20'000; ///< For its motor to spin up, or a disc to be recognized.
  bool interrupts = false; ///< Raise interrupts at the end of commands; `Env::relax()` can then wait for them.
};

/** @brief The drive on one port of an `ahci_controller`, usable through `block_device_ref`. */
template <typename Env, typename Space = device_io_space> class RELOCO_POINTER ahci_port {
public:
  using controller = ahci_controller<Env, Space>;
  /** @brief The most one command moves; larger requests take several. */
  static constexpr std::size_t max_transfer = 128 * 1024;
  /** @brief DMA memory needed, whatever its alignment: command list, received FISes, a command table and the bounce
   * buffer. */
  [[nodiscard]] static constexpr std::size_t dma_bytes() noexcept { return 3 * 1024 + max_transfer; }

  /** @param index One for which `drives.has_port` is true. @param dma At least `dma_bytes()`, the port's until
   * `stop()`; below 4 GiB for controllers without 64-bit addresses. */
  ahci_port(const controller &drives RELOCO_LIFETIMEBOUND, unsigned index, dma_region dma RELOCO_LIFETIMEBOUND,
            const ahci_options &opts = {}) noexcept
      : host_(drives), index_(index), dma_(dma), opts_(opts) {}
  ahci_port(const ahci_port &) = delete;
  ahci_port &operator=(const ahci_port &) = delete;

  /**
   * @brief Resets the link, and identifies the drive. Also restarts a port that failed. `error::no_such_device` if
   * nothing is connected, `error::unsupported_operation` if it is something other than a disk or a CD/DVD drive or
   * the DMA memory is out of the controller's reach, `error::not_found` if there is no disc in the drive.
   */
  [[nodiscard]] reloco::result<void> start() noexcept {
    usable_.set(false);
    info_ = {};
    if (!host_.has_port(index_))
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_RETURN_IF_ERROR(carve());
    RELOCO_RETURN_IF_ERROR(halt());
    RELOCO_RETURN_IF_ERROR(put(ahci::port::ie, 0));
    RELOCO_RETURN_IF_ERROR(put64(ahci::port::clb, list_.bus()));
    RELOCO_RETURN_IF_ERROR(put64(ahci::port::fb, received_.bus()));
    RELOCO_RETURN_IF_ERROR(connect());
    if (opts_.interrupts)
      RELOCO_RETURN_IF_ERROR(put(ahci::port::ie, ahci::is_done | ahci::is_fatal));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t signature, get(ahci::port::sig));
    if (signature != ahci::signature_disk && signature != ahci::signature_packet)
      return reloco::unexpected(reloco::error::unsupported_operation);
    info_.optical = signature == ahci::signature_packet;
    RELOCO_RETURN_IF_ERROR(run());
    usable_.set(true);
    const auto known = identify();
    if (!known)
      usable_.set(false);
    return known;
  }

  /** @brief Writes back what the drive has cached, and gives the DMA memory back. */
  [[nodiscard]] reloco::result<void> stop() noexcept {
    const auto flushed = usable_.get() ? try_flush() : reloco::result<void>{};
    usable_.set(false);
    RELOCO_RETURN_IF_ERROR(put(ahci::port::ie, 0));
    RELOCO_RETURN_IF_ERROR(halt());
    return flushed;
  }

  /** @brief What the drive said about itself; valid after `start()`. */
  [[nodiscard]] const ahci::drive_info &info() const & noexcept RELOCO_LIFETIMEBOUND { return info_; }
  [[nodiscard]] const ahci::drive_info &info() const && = delete;

  [[nodiscard]] std::size_t block_size() const noexcept { return info_.block_size; }
  [[nodiscard]] std::uint64_t block_count() const noexcept { return info_.blocks; }
  [[nodiscard]] bool is_read_only() const noexcept { return info_.optical; }

  [[nodiscard]] reloco::result<void> try_read_blocks(std::uint64_t lba, reloco::span<std::byte> dst) const noexcept {
    for (std::size_t done = 0; done < dst.size();) {
      const std::size_t n = dst.size() - done < max_transfer ? dst.size() - done : max_transfer;
      RELOCO_RETURN_IF_ERROR(move(lba + done / block_size(), n, false));
      dst.subspan(done, n).copy_from(reloco::span<const std::byte>(buffer_.bytes(0, n).as_bytes()));
      done += n;
    }
    return {};
  }
  [[nodiscard]] reloco::result<void> try_write_blocks(std::uint64_t lba,
                                                      reloco::span<const std::byte> src) const noexcept {
    if (info_.optical)
      return reloco::unexpected(reloco::error::unsupported_operation);
    for (std::size_t done = 0; done < src.size();) {
      const std::size_t n = src.size() - done < max_transfer ? src.size() - done : max_transfer;
      buffer_.bytes(0, n).as_writable_bytes().copy_from(src.subspan(done, n));
      RELOCO_RETURN_IF_ERROR(move(lba + done / block_size(), n, true));
      done += n;
    }
    return {};
  }
  /** @brief Makes every completed write durable. */
  [[nodiscard]] reloco::result<void> try_flush() const noexcept {
    if (!info_.write_cache)
      return {};
    request r;
    r.command = info_.lba48 ? ahci::ata_flush_ext : ahci::ata_flush;
    return execute(r);
  }

private:
  using packet = reloco::array<std::uint8_t, 12>;

  struct request {
    std::uint8_t command = 0;
    std::uint8_t features = 0;
    std::uint8_t device = 0;
    std::uint64_t lba = 0;
    std::uint16_t count = 0;
    std::size_t bytes = 0; ///< To move through the bounce buffer.
    bool write = false;
    bool is_packet = false; ///< `cdb` is the command proper.
    packet cdb{};
  };

  [[nodiscard]] reloco::result<void> carve() noexcept {
    if (!host_.wide_ && reloco::saturating_sum(dma_.bus(), dma_.size()) > (std::uint64_t{1} << 32))
      return reloco::unexpected(reloco::error::unsupported_operation);
    dma_region left = dma_;
    RELOCO_ASSIGN_OR_RETURN(list_, left.take_front(1024, 1024));
    RELOCO_ASSIGN_OR_RETURN(received_, left.take_front(256, 256));
    RELOCO_ASSIGN_OR_RETURN(table_, left.take_front(table_size, 128));
    RELOCO_ASSIGN_OR_RETURN(buffer_, left.take_front(max_transfer, 64));
    list_.zero();
    received_.zero();
    table_.zero();
    return {};
  }

  // ---- the port ----

  /** Stops the port's use of memory. */
  [[nodiscard]] reloco::result<void> halt() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(std::uint32_t v, get(ahci::port::cmd));
    v &= ~ahci::cmd_start;
    RELOCO_RETURN_IF_ERROR(put(ahci::port::cmd, v));
    RELOCO_RETURN_IF_ERROR(wait(ahci::port::cmd, ahci::cmd_running, 0, 500));
    RELOCO_RETURN_IF_ERROR(put(ahci::port::cmd, v & ~ahci::cmd_receive));
    return wait(ahci::port::cmd, ahci::cmd_receive_running, 0, 500);
  }

  /** Resets the link and waits until the drive is ready for commands. */
  [[nodiscard]] reloco::result<void> connect() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, get(ahci::port::cmd));
    env().barrier();
    RELOCO_RETURN_IF_ERROR(put(ahci::port::cmd, (v & 0x0FFF'FFFFu) | ahci::cmd_link_active | ahci::cmd_power_on |
                                                    ahci::cmd_spin_up | ahci::cmd_receive));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t control, get(ahci::port::sctl));
    // No power saving on the link, and a reset for at least a millisecond.
    const std::uint32_t quiet = (control & ~0xF0Fu) | 0x300;
    RELOCO_RETURN_IF_ERROR(put(ahci::port::sctl, quiet | 1));
    pause(2);
    RELOCO_RETURN_IF_ERROR(put(ahci::port::sctl, quiet));
    if (!wait(ahci::port::ssts, 0xF, 3, opts_.link_timeout_ms))
      return reloco::unexpected(reloco::error::no_such_device);
    RELOCO_RETURN_IF_ERROR(clear());
    return wait(ahci::port::tfd, ahci::tfd_busy | ahci::tfd_data, 0, opts_.ready_timeout_ms);
  }

  /** Forgets errors and events. */
  [[nodiscard]] reloco::result<void> clear() const noexcept {
    RELOCO_RETURN_IF_ERROR(put(ahci::port::serr, 0xFFFF'FFFFu));
    RELOCO_RETURN_IF_ERROR(put(ahci::port::is, 0xFFFF'FFFFu));
    return host_.put(ahci::is, std::uint32_t{1} << index_);
  }

  [[nodiscard]] reloco::result<void> run() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, get(ahci::port::cmd));
    return put(ahci::port::cmd,
               (v & ~ahci::cmd_atapi) | (info_.optical ? ahci::cmd_atapi : 0) | ahci::cmd_receive | ahci::cmd_start);
  }

  /** After a command that failed: the port takes no other before this. */
  [[nodiscard]] reloco::result<void> recover() const noexcept {
    RELOCO_RETURN_IF_ERROR(halt());
    RELOCO_RETURN_IF_ERROR(clear());
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t state, get(ahci::port::tfd));
    if ((state & (ahci::tfd_busy | ahci::tfd_data)) != 0)
      RELOCO_RETURN_IF_ERROR(connect());
    return run();
  }

  // ---- commands ----

  /** Runs one command and waits for it. */
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> execute(const request &r) const noexcept {
    if (!usable_.get())
      return reloco::unexpected(reloco::error::not_initialized);
    // A register FIS from the host, which is what ATA commands travel in.
    table_.store_le(0, std::uint32_t{0x8027} | (std::uint32_t{r.command} << 16) | (std::uint32_t{r.features} << 24));
    table_.store_le(4, static_cast<std::uint32_t>(r.lba & 0xFF'FFFF) | (std::uint32_t{r.device} << 24));
    table_.store_le(8, static_cast<std::uint32_t>((r.lba >> 24) & 0xFF'FFFF));
    table_.store_le(12, std::uint32_t{r.count});
    table_.store_le(16, std::uint32_t{0});
    if (r.is_packet)
      for (std::size_t i = 0; i < r.cdb.size(); ++i)
        table_.template store<std::uint8_t>(0x40 + i, r.cdb[i]);
    table_.store_le(0x80, static_cast<std::uint32_t>(buffer_.bus() & 0xFFFF'FFFF));
    table_.store_le(0x84, static_cast<std::uint32_t>(std::uint64_t{buffer_.bus()} >> 32));
    table_.store_le(0x88, std::uint32_t{0});
    table_.store_le(0x8C, static_cast<std::uint32_t>(r.bytes == 0 ? 0 : r.bytes - 1));
    list_.store_le(0, 5u | (r.is_packet ? 1u << 5 : 0u) | (r.write ? 1u << 6 : 0u) | (r.bytes != 0 ? 1u << 16 : 0u));
    list_.store_le(4, std::uint32_t{0});
    list_.store_le(8, static_cast<std::uint32_t>(table_.bus() & 0xFFFF'FFFF));
    list_.store_le(12, static_cast<std::uint32_t>(std::uint64_t{table_.bus()} >> 32));
    env().barrier();
    RELOCO_RETURN_IF_ERROR(put(ahci::port::ci, 1));
    const auto done = finish();
    if (!done) {
      const bool gone = done.error() == reloco::error::timed_out || done.error() == reloco::error::no_such_device;
      if (gone || !recover()) {
        // The controller may still write to the buffer: only a reset takes that back.
        usable_.set(false);
        (void)halt();
      }
    }
    return done;
  }

  [[nodiscard]] reloco::result<void> finish() const noexcept {
    const std::uint64_t start = env().now_ms();
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t events, get(ahci::port::is));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t pending, get(ahci::port::ci));
      if ((events & ahci::is_fatal) != 0)
        return failure();
      if ((pending & 1) == 0) {
        // The data was written before the command ended; do not read it before.
        env().barrier();
        RELOCO_RETURN_IF_ERROR(clear());
        RELOCO_ASSIGN_OR_RETURN(const std::uint32_t state, get(ahci::port::tfd));
        if ((state & (ahci::tfd_error | ahci::tfd_fault)) != 0)
          return failure();
        return {};
      }
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t link, get(ahci::port::ssts));
      if ((link & 0xF) != 3)
        return reloco::unexpected(reloco::error::no_such_device);
      if (env().now_ms() - start > opts_.command_timeout_ms)
        return reloco::unexpected(reloco::error::timed_out);
      if (opts_.interrupts)
        RELOCO_RETURN_IF_ERROR(host_.put(ahci::ghc, ahci::ghc_enable | ahci::ghc_interrupts));
      env().relax();
    }
  }

  /** Why the command failed, from the drive's error register. */
  [[nodiscard]] reloco::unexpected<reloco::error> failure() const noexcept {
    const std::uint32_t state = get(ahci::port::tfd).value_or(0);
    const std::uint32_t why = (state & ahci::tfd_error) != 0 ? (state >> 8) & 0xFF : 0;
    if (!info_.optical && (why & 0x10) != 0) // no such address
      return reloco::unexpected(reloco::error::out_of_range);
    return reloco::unexpected(reloco::error::io_error);
  }

  /** Moves @p bytes (at most `max_transfer`) between the bounce buffer and @p lba on. */
  [[nodiscard]] reloco::result<void> move(std::uint64_t lba, std::size_t bytes, bool write) const noexcept {
    request r;
    r.bytes = bytes;
    r.write = write;
    const auto blocks = static_cast<std::uint32_t>(bytes / block_size());
    if (info_.optical) {
      r = packet_request(ahci::scsi_read_12, bytes);
      if (lba > 0xFFFF'FFFFu)
        return reloco::unexpected(reloco::error::out_of_range);
      put_be32(r.cdb, 2, static_cast<std::uint32_t>(lba));
      put_be32(r.cdb, 6, blocks);
      return execute_packet(r);
    }
    r.device = 0x40;
    r.lba = lba;
    r.count = static_cast<std::uint16_t>(blocks);
    if (info_.lba48) {
      r.command = write ? ahci::ata_write_dma_ext : ahci::ata_read_dma_ext;
    } else {
      if (reloco::saturating_sum(lba, blocks) > (1u << 28))
        return reloco::unexpected(reloco::error::out_of_range);
      r.command = write ? ahci::ata_write_dma : ahci::ata_read_dma; // 256 blocks at most, counted as 0
      r.device |= static_cast<std::uint8_t>(lba >> 24);
      r.lba = lba & 0xFF'FFFF;
      r.count &= 0xFF;
    }
    return execute(r);
  }

  // ---- drives ----

  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> identify() noexcept {
    request r;
    r.command = info_.optical ? ahci::ata_identify_packet : ahci::ata_identify;
    r.bytes = 512;
    RELOCO_RETURN_IF_ERROR(execute(r));
    for (std::size_t i = 0; i < info_.serial.size(); ++i)
      info_.serial[i] = letter(10, i);
    for (std::size_t i = 0; i < info_.model.size(); ++i)
      info_.model[i] = letter(27, i);
    if ((word(49) & (1u << 8)) == 0)
      return reloco::unexpected(reloco::error::unsupported_operation); // without DMA
    if (info_.optical) {
      directed_ = (word(62) & (1u << 15)) != 0;
      return find_disc();
    }
    info_.lba48 = (word(83) & (1u << 10)) != 0;
    info_.write_cache = (word(85) & (1u << 5)) != 0;
    info_.rotating = word(217) != 1;
    info_.blocks = word(60) | (std::uint32_t{word(61)} << 16);
    if (info_.lba48)
      info_.blocks = buffer_.template load_le<std::uint64_t>(200);
    if ((word(106) & 0xD000) == 0x5000) // blocks are not of 256 words
      info_.block_size = (word(117) | (std::uint32_t{word(118)} << 16)) * 2;
    const std::uint32_t size = info_.block_size;
    if (info_.blocks == 0 || size < 512 || size > 4096 || (size & (size - 1)) != 0)
      return reloco::unexpected(reloco::error::unsupported_operation);
    return {};
  }
  [[nodiscard]] std::uint16_t word(std::size_t i) const noexcept {
    return buffer_.template load_le<std::uint16_t>(i * 2);
  }
  /** Text comes as words with the first character in the high byte. */
  [[nodiscard]] char letter(std::size_t word_at, std::size_t i) const noexcept {
    return static_cast<char>(buffer_.template load<std::uint8_t>((word_at * 2 + i) ^ 1));
  }

  // ---- CD and DVD drives: SCSI commands ----

  static void put_be32(packet &p, std::size_t at, std::uint32_t v) noexcept {
    for (std::size_t i = 0; i < 4; ++i)
      p[at + i] = static_cast<std::uint8_t>((v >> (24 - 8 * i)) & 0xFF);
  }
  [[nodiscard]] std::uint32_t be32(std::size_t at) const noexcept {
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < 4; ++i)
      v = (v << 8) | buffer_.template load<std::uint8_t>(at + i);
    return v;
  }
  [[nodiscard]] request packet_request(std::uint8_t command, std::size_t bytes) const noexcept {
    request r;
    r.command = ahci::ata_packet;
    r.features = static_cast<std::uint8_t>(bytes == 0 ? 0 : (directed_ ? 5 : 1)); // by DMA, to us
    r.bytes = bytes;
    r.is_packet = true;
    r.cdb[0] = command;
    return r;
  }
  /** `execute`, and the drive's own words for what went wrong. `error::try_again`: it gets ready, or it had news. */
  [[nodiscard]] reloco::result<void> execute_packet(const request &r) const noexcept {
    const auto done = execute(r);
    if (done || !usable_.get())
      return done;
    request ask = packet_request(ahci::scsi_request_sense, 18);
    ask.cdb[4] = 18;
    RELOCO_RETURN_IF_ERROR(execute(ask));
    const std::uint32_t key = buffer_.template load<std::uint8_t>(2) & 0xF;
    const std::uint32_t detail = buffer_.template load<std::uint8_t>(12);
    if (detail == 0x3A) // no disc
      return reloco::unexpected(reloco::error::not_found);
    if (detail == 0x21) // no such address
      return reloco::unexpected(reloco::error::out_of_range);
    if (key == 6 || (key == 2 && detail == 0x04))
      return reloco::unexpected(reloco::error::try_again);
    return done;
  }
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> find_disc() noexcept {
    const std::uint64_t start = env().now_ms();
    for (;;) {
      const auto ready = execute_packet(packet_request(ahci::scsi_test_unit_ready, 0));
      if (ready)
        break;
      if (ready.error() != reloco::error::try_again)
        return ready;
      if (env().now_ms() - start > opts_.ready_timeout_ms)
        return reloco::unexpected(reloco::error::timed_out);
    }
    RELOCO_RETURN_IF_ERROR(execute_packet(packet_request(ahci::scsi_read_capacity, 8)));
    info_.blocks = std::uint64_t{be32(0)} + 1;
    info_.block_size = be32(4);
    // Some drives say 2352, the size with what surrounds the data.
    if (info_.block_size < 512 || info_.block_size > 4096 || (info_.block_size & (info_.block_size - 1)) != 0)
      info_.block_size = 2048;
    return {};
  }

  // ---- registers ----

  [[nodiscard]] const Env &env() const noexcept { return host_.env_; }
  void pause(std::uint32_t ms) const noexcept {
    const std::uint64_t start = env().now_ms();
    while (env().now_ms() - start <= ms)
      ;
  }
  [[nodiscard]] std::uint64_t at(std::uint64_t reg) const noexcept {
    return ahci::port_base + index_ * ahci::port_stride + reg;
  }
  [[nodiscard]] reloco::result<void> wait(std::uint64_t reg, std::uint32_t mask, std::uint32_t want,
                                          std::uint32_t ms) const noexcept {
    return host_.wait(at(reg), mask, want, ms);
  }
  [[nodiscard]] reloco::result<std::uint32_t> get(std::uint64_t reg) const noexcept { return host_.get(at(reg)); }
  [[nodiscard]] reloco::result<void> put(std::uint64_t reg, std::uint32_t v) const noexcept {
    return host_.put(at(reg), v);
  }
  [[nodiscard]] reloco::result<void> put64(std::uint64_t reg, std::uint64_t v) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(reg, static_cast<std::uint32_t>(v & 0xFFFF'FFFF)));
    return host_.wide_ ? put(reg + 4, static_cast<std::uint32_t>(v >> 32)) : reloco::result<void>{};
  }

  static constexpr std::size_t table_size = 0x80 + 16; ///< With one region: the buffer is in one piece.

  const controller &host_;
  unsigned index_;
  dma_region dma_;
  ahci_options opts_;
  dma_region list_{};
  dma_region received_{};
  dma_region table_{};
  dma_region buffer_{};
  ahci::drive_info info_{};
  bool directed_ = false; ///< Packet commands say which way the data goes.
  reloco::cell<bool> usable_{false};
};

template <typename Env, typename Space> struct block_device_traits<ahci_port<Env, Space>> {
  using backend = ahci_port<Env, Space>;
  static std::size_t block_size(backend &b) noexcept { return b.block_size(); }
  static std::uint64_t block_count(backend &b) noexcept { return b.block_count(); }
  static bool is_read_only(backend &b) noexcept { return b.is_read_only(); }
  static reloco::result<void> try_read_blocks(backend &b, std::uint64_t lba, reloco::span<std::byte> dst) noexcept {
    return b.try_read_blocks(lba, dst);
  }
  static reloco::result<void> try_write_blocks(backend &b, std::uint64_t lba,
                                               reloco::span<const std::byte> src) noexcept {
    return b.try_write_blocks(lba, src);
  }
  static reloco::result<void> try_flush(backend &b) noexcept { return b.try_flush(); }
};

} // namespace structo::hw
