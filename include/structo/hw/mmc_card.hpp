// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file mmc_card.hpp
 * @brief `structo::hw::mmc_card<Host, Env>`: an SD card or an eMMC as a `block_device_ref` disk, and the boot and RPMB
 * partitions of an eMMC.
 *
 * @code
 * using host_type = structo::hw::sdhci<my_env>;
 * host_type host(regs, env, dma);
 * RELOCO_RETURN_IF_ERROR(host.start());
 * reloco::array<std::byte, 512> work;    // only for try_open()
 * RELOCO_ASSIGN_OR_RETURN(auto card, structo::hw::mmc_card<host_type, my_env>::try_open(host, env, work));
 * structo::hw::block_device_ref disk(card);
 *
 * auto boot = card.boot_partition(0);    // eMMC: a disk as well
 * auto rpmb_port = card.rpmb_port();     // the transport of rpmb.hpp
 * structo::hw::rpmb<decltype(rpmb_port), my_keys> store(rpmb_port, keys);
 * @endcode
 *
 * - The bus runs at up to 50 MHz (SD) or 52 MHz (eMMC), with as many lines as both ends have.
 * - A write returns once the card has it in its flash: an eMMC's cache stays off.
 * - All of an eMMC's partitions share the chip, and only one thread may use any of them at a time.
 * - The card must stay in its slot. After another was put in, start again with `host.start()`.
 * - Not supported: SDIO, cards of more than 2 TB, locked cards, and MMC cards older than version 4.
 */

#include "block_device_ref.hpp"
#include "mmc_host.hpp"

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::hw {

enum class mmc_kind : std::uint8_t { sd, emmc };

struct mmc_card_info {
  mmc_kind kind = mmc_kind::sd;
  std::uint64_t blocks = 0;              ///< Of 512 bytes, in the main partition.
  std::uint32_t boot_blocks = 0;         ///< eMMC: in each of the two boot partitions.
  std::uint32_t rpmb_blocks = 0;         ///< eMMC: of 512 bytes, in the RPMB. It holds twice as many of 256 bytes.
  std::uint32_t rpmb_atomic_blocks = 1;  ///< eMMC: of 256 bytes, that one RPMB write has all or none of: 1 or 32.
  reloco::array<std::uint32_t, 4> cid{}; ///< The card's identification, the highest bits first.
  mmc_bus bus{};                         ///< How it is driven.
  bool read_only = false;
};

template <typename Host, typename Env> class mmc_partition;
template <typename Host, typename Env> class emmc_rpmb_port;

template <typename Host, typename Env> class RELOCO_POINTER mmc_card {
public:
  static constexpr std::size_t block_size = 512;

  // Only one may keep track of the partition that is chosen.
  mmc_card(const mmc_card &) = delete;
  mmc_card &operator=(const mmc_card &) = delete;
  mmc_card(mmc_card &&) noexcept = default;

  /**
   * @brief Finds out what is there and sets it up. @p work has 512 bytes at least.
   *
   * `not_found` if nothing answers, `unsupported_operation` for cards that this cannot use.
   */
  [[nodiscard]] static reloco::result<mmc_card> try_open(const Host &host RELOCO_LIFETIMEBOUND,
                                                         const Env &env RELOCO_LIFETIMEBOUND,
                                                         reloco::span<std::byte> work) noexcept {
    if (work.size() < block_size)
      return reloco::unexpected(error::invalid_argument);
    mmc_card out(host, env);
    RELOCO_RETURN_IF_ERROR(out.identify(work.first(block_size)));
    return out;
  }

  [[nodiscard]] const mmc_card_info &info() const & noexcept RELOCO_LIFETIMEBOUND { return info_; }
  [[nodiscard]] std::uint64_t block_count() const noexcept { return info_.blocks; }
  [[nodiscard]] bool is_read_only() const noexcept { return info_.read_only; }

  [[nodiscard]] reloco::result<void> try_read_blocks(std::uint64_t lba, reloco::span<std::byte> dst) const noexcept {
    return read(user, info_.blocks, lba, dst);
  }
  [[nodiscard]] reloco::result<void> try_write_blocks(std::uint64_t lba,
                                                      reloco::span<const std::byte> src) const noexcept {
    return write(user, info_.blocks, lba, src);
  }

  /** @brief eMMC: boot partition 0 or 1. It has no blocks if the card has no such partition. */
  [[nodiscard]] mmc_partition<Host, Env> boot_partition(unsigned which) const noexcept RELOCO_LIFETIMEBOUND;
  /** @brief eMMC: how `rpmb` reaches the RPMB. */
  [[nodiscard]] emmc_rpmb_port<Host, Env> rpmb_port() const noexcept RELOCO_LIFETIMEBOUND;

private:
  using error = reloco::error;
  friend class mmc_partition<Host, Env>;
  friend class emmc_rpmb_port<Host, Env>;

  static constexpr std::uint8_t user = 0, rpmb = 3; // and 1 and 2 for booting

  mmc_card(const Host &host RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND) noexcept
      : host_(host), env_(env) {}

  // ---- commands ----

  [[nodiscard]] RELOCO_NOINLINE reloco::result<std::uint32_t> run(const mmc_command &c) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const mmc_response r, host_.execute(c));
    if (c.reply == mmc_reply::r1 || c.reply == mmc_reply::r1_busy)
      RELOCO_RETURN_IF_ERROR(mmc_check_status(r.words[0]));
    return std::uint32_t{r.words[0]};
  }
  [[nodiscard]] reloco::result<std::uint32_t> send(std::uint8_t index, std::uint32_t argument,
                                                   mmc_reply reply = mmc_reply::r1) const noexcept {
    mmc_command c;
    c.index = index;
    c.argument = argument;
    c.reply = reply;
    return run(c);
  }
  /** A command that only SD cards have. */
  [[nodiscard]] reloco::result<std::uint32_t> send_sd(std::uint8_t index, std::uint32_t argument,
                                                      mmc_reply reply = mmc_reply::r1) const noexcept {
    RELOCO_RETURN_IF_ERROR(send(55, address_));
    return send(index, argument, reply);
  }
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> fetch(std::uint8_t index, std::uint32_t argument,
                                                           reloco::span<std::byte> to) const noexcept {
    mmc_command c;
    c.index = index;
    c.argument = argument;
    c.in = to;
    c.block_size = static_cast<std::uint16_t>(to.size());
    RELOCO_RETURN_IF_ERROR(run(c));
    return {};
  }

  /** Waits until the card is done with what it was told, and returns what was wrong with that. */
  [[nodiscard]] reloco::result<void> ready() const noexcept {
    constexpr std::uint32_t can_take_data = 1u << 8, state = 0xFu << 9, transfer = 4u << 9;
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      const bool late = env_.now_ms() - start > busy_ms;
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t s, send(13, address_));
      if ((s & (can_take_data | state)) == (can_take_data | transfer))
        return {};
      if (late)
        return reloco::unexpected(error::timed_out);
      env_.relax();
    }
  }
  /** After data went wrong: the card may still be sending, or waiting for more. */
  void recover() const noexcept {
    (void)send(12, 0, mmc_reply::r1_busy);
    (void)ready(); // the first answer has the old error
    (void)ready();
  }
  void pause(std::uint32_t ms) const noexcept {
    const std::uint64_t start = env_.now_ms();
    while (env_.now_ms() - start <= ms)
      env_.relax();
  }

  // ---- data ----

  /** Makes the commands for data go to @p partition. */
  [[nodiscard]] reloco::result<void> select(std::uint8_t partition) const noexcept {
    if (partition_.get() == partition)
      return {};
    constexpr std::uint8_t partition_config = 179;
    const auto now = static_cast<std::uint8_t>((partition_config_ & ~7u) | partition);
    partition_.set(nowhere);
    RELOCO_RETURN_IF_ERROR(set_byte(partition_config, now));
    partition_.set(partition);
    return {};
  }
  /** Sets a byte of an eMMC's EXT_CSD. */
  [[nodiscard]] reloco::result<void> set_byte(std::uint8_t index, std::uint8_t value) const noexcept {
    RELOCO_RETURN_IF_ERROR(
        send(6, 3u << 24 | std::uint32_t{index} << 16 | std::uint32_t{value} << 8, mmc_reply::r1_busy));
    return ready();
  }

  [[nodiscard]] static reloco::result<void> check_range(std::uint64_t blocks, std::uint64_t lba,
                                                        std::size_t bytes) noexcept {
    if (bytes % block_size != 0)
      return reloco::unexpected(error::invalid_argument);
    return lba > blocks || bytes / block_size > blocks - lba ? reloco::unexpected(error::out_of_range)
                                                             : reloco::result<void>();
  }
  [[nodiscard]] mmc_command blocks_command(std::uint8_t one, std::uint64_t lba, std::size_t bytes) const noexcept {
    mmc_command c;
    c.multiple = c.stop = bytes > block_size;
    c.index = static_cast<std::uint8_t>(c.multiple ? one + 1 : one);
    c.argument = static_cast<std::uint32_t>(by_blocks_ ? lba : lba * block_size);
    c.timeout_ms = busy_ms;
    return c;
  }
  [[nodiscard]] std::size_t most() const noexcept {
    return std::min<std::size_t>(host_.max_transfer(), std::size_t{0xFFFF} * block_size);
  }

  [[nodiscard]] reloco::result<void> read(std::uint8_t partition, std::uint64_t blocks, std::uint64_t lba,
                                          reloco::span<std::byte> dst) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_range(blocks, lba, dst.size()));
    RELOCO_RETURN_IF_ERROR(select(partition));
    while (!dst.empty()) {
      const std::size_t n = std::min(dst.size(), most());
      mmc_command c = blocks_command(17, lba, n);
      c.in = dst.first(n);
      if (const auto r = run(c); !r) {
        recover();
        return reloco::unexpected(r.error());
      }
      lba += n / block_size;
      dst = dst.subspan(n);
    }
    return {};
  }
  [[nodiscard]] reloco::result<void> write(std::uint8_t partition, std::uint64_t blocks, std::uint64_t lba,
                                           reloco::span<const std::byte> src) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_range(blocks, lba, src.size()));
    if (info_.read_only)
      return reloco::unexpected(error::permission_denied);
    RELOCO_RETURN_IF_ERROR(select(partition));
    while (!src.empty()) {
      const std::size_t n = std::min(src.size(), most());
      mmc_command c = blocks_command(24, lba, n);
      c.out = src.first(n);
      if (const auto r = run(c); !r) {
        recover();
        return reloco::unexpected(r.error());
      }
      RELOCO_RETURN_IF_ERROR(ready());
      lba += n / block_size;
      src = src.subspan(n);
    }
    return {};
  }

  /** Frames of the RPMB: a write is told in advance how many blocks there are, and whether to be atomic. */
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> rpmb_frames(mmc_command c, bool reliable) const noexcept {
    if (info_.rpmb_blocks == 0)
      return reloco::unexpected(error::unsupported_operation);
    if (c.data_size() == 0 || c.data_size() % block_size != 0 || c.data_size() > most())
      return reloco::unexpected(error::invalid_argument);
    RELOCO_RETURN_IF_ERROR(select(rpmb));
    RELOCO_RETURN_IF_ERROR(
        send(23, static_cast<std::uint32_t>(c.data_size() / block_size) | (reliable ? 1u << 31 : 0u)));
    c.multiple = true;
    c.timeout_ms = busy_ms;
    if (const auto r = run(c); !r) {
      recover();
      return reloco::unexpected(r.error());
    }
    return ready();
  }

  // ---- what is there ----

  /** Bits @p high to @p low of a long response. */
  [[nodiscard]] static std::uint32_t bits(const reloco::array<std::uint32_t, 4> &r, unsigned high,
                                          unsigned low) noexcept {
    std::uint32_t v = 0;
    for (unsigned i = high + 1; i-- != low;)
      v = v << 1 | (r[3 - i / 32] >> (i % 32) & 1);
    return v;
  }

  [[nodiscard]] reloco::result<void> identify(reloco::span<std::byte> work) noexcept {
    RELOCO_RETURN_IF_ERROR(host_.set_bus(mmc_bus{}));
    pause(2); // 74 clocks
    RELOCO_RETURN_IF_ERROR(send(0, 0, mmc_reply::none));
    pause(1);
    const auto sd = wake_sd();
    if (!sd && sd.error() != error::not_found)
      return sd;
    if (!sd) {
      RELOCO_RETURN_IF_ERROR(send(0, 0, mmc_reply::none));
      pause(1);
      RELOCO_RETURN_IF_ERROR(wake_emmc());
      info_.kind = mmc_kind::emmc;
    }

    reloco::array<std::uint32_t, 4> csd;
    RELOCO_RETURN_IF_ERROR(choose(csd));
    info_.read_only = host_.write_protected() || bits(csd, 13, 12) != 0;
    info_.bus = {25'000'000, 1, false};
    return info_.kind == mmc_kind::sd ? set_up_sd(csd, work) : set_up_emmc(csd, work);
  }
  /** Gives the card its address, reads what it is, and selects it. */
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> choose(reloco::array<std::uint32_t, 4> &csd) noexcept {
    RELOCO_RETURN_IF_ERROR(fetch_register(2, 0, csd)); // the other register, for now
    info_.cid = csd;
    if (info_.kind == mmc_kind::sd) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t r, send_address());
      address_ = r & 0xFFFF'0000; // the card chooses
    } else {
      RELOCO_RETURN_IF_ERROR(send(3, 1u << 16));
      address_ = 1u << 16;
    }
    RELOCO_RETURN_IF_ERROR(fetch_register(9, address_, csd));
    RELOCO_RETURN_IF_ERROR(send(7, address_, mmc_reply::r1_busy));
    return {};
  }
  /** A command with a long response. */
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void>
  fetch_register(std::uint8_t index, std::uint32_t argument, reloco::array<std::uint32_t, 4> &to) const noexcept {
    mmc_command c;
    c.index = index;
    c.argument = argument;
    c.reply = mmc_reply::r2;
    RELOCO_ASSIGN_OR_RETURN(const mmc_response r, host_.execute(c));
    to = r.words;
    return {};
  }
  /** The response to CMD3 of an SD card has another layout than the status. */
  [[nodiscard]] RELOCO_NOINLINE reloco::result<std::uint32_t> send_address() const noexcept {
    mmc_command c;
    c.index = 3;
    RELOCO_ASSIGN_OR_RETURN(const mmc_response r, host_.execute(c));
    return std::uint32_t{r.words[0]};
  }

  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> wake_sd() noexcept {
    mmc_command c;
    c.index = 8; // which cards older than version 2 do not know
    c.argument = 0x1AA;
    const auto second = host_.execute(c);
    if (second && (second->words[0] & 0xFFF) != 0x1AA)
      return reloco::unexpected(error::unsupported_operation);
    if (!second && second.error() != error::timed_out)
      return reloco::unexpected(second.error());
    const std::uint32_t wanted = (host_.voltages() & 0x00FF'8000) | (second ? 1u << 30 : 0u);
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      const bool late = env_.now_ms() - start > 1'500;
      const auto ocr = send_sd(41, wanted, mmc_reply::r3);
      if (!ocr)
        return reloco::unexpected(ocr.error() == error::timed_out ? error::not_found : ocr.error());
      if ((*ocr >> 31) != 0) {
        by_blocks_ = (*ocr & (1u << 30)) != 0;
        return {};
      }
      if (late)
        return reloco::unexpected(error::timed_out);
      env_.relax();
    }
  }
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> wake_emmc() noexcept {
    const std::uint32_t wanted = (host_.voltages() & 0x00FF'8080) | 1u << 30;
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      const bool late = env_.now_ms() - start > 1'500;
      const auto ocr = send(1, wanted, mmc_reply::r3);
      if (!ocr)
        return reloco::unexpected(ocr.error() == error::timed_out ? error::not_found : ocr.error());
      if ((*ocr >> 31) != 0) {
        by_blocks_ = (*ocr & (1u << 30)) != 0;
        return {};
      }
      if (late)
        return reloco::unexpected(error::timed_out);
      env_.relax();
    }
  }

  /** Of cards up to 2 GB. */
  [[nodiscard]] static std::uint64_t old_capacity(const reloco::array<std::uint32_t, 4> &csd) noexcept {
    const std::uint32_t log2 = bits(csd, 83, 80) + bits(csd, 49, 47) + 2;
    const std::uint64_t bytes = (std::uint64_t{bits(csd, 73, 62)} + 1) << (log2 & 31);
    return bytes / block_size;
  }

  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> set_up_sd(const reloco::array<std::uint32_t, 4> &csd,
                                                               reloco::span<std::byte> work) noexcept {
    const std::uint32_t version = bits(csd, 127, 126);
    if (version > 1)
      return reloco::unexpected(error::unsupported_operation);
    info_.blocks = version == 1 ? (std::uint64_t{bits(csd, 69, 48)} + 1) * 1024 : old_capacity(csd);
    RELOCO_RETURN_IF_ERROR(host_.set_bus(info_.bus));
    RELOCO_RETURN_IF_ERROR(send(16, block_size));

    const reloco::span<std::byte> scr = work.first(8);
    RELOCO_RETURN_IF_ERROR(send(55, address_));
    RELOCO_RETURN_IF_ERROR(fetch(51, 0, scr));
    const bool four = (std::to_integer<unsigned>(scr[1]) & 4) != 0,
               can_switch = (std::to_integer<unsigned>(scr[0]) & 0xF) != 0;
    if (four && host_.max_width() >= 4) {
      RELOCO_RETURN_IF_ERROR(send_sd(6, 2));
      info_.bus.width = 4;
      RELOCO_RETURN_IF_ERROR(host_.set_bus(info_.bus));
    }
    if (!can_switch || !host_.high_speed())
      return {};
    // First ask, then switch. Both return 64 bytes, with what is possible, and what is now.
    const reloco::span<std::byte> modes = work.first(64);
    if (!fetch(6, 0x00FF'FFF1, modes) || (std::to_integer<unsigned>(modes[13]) & 2) == 0)
      return ready();
    RELOCO_RETURN_IF_ERROR(fetch(6, 0x80FF'FFF1, modes));
    if ((std::to_integer<unsigned>(modes[16]) & 0xF) != 1)
      return {};
    info_.bus.hz = 50'000'000;
    info_.bus.high_speed = true;
    return host_.set_bus(info_.bus);
  }

  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> set_up_emmc(const reloco::array<std::uint32_t, 4> &csd,
                                                                 reloco::span<std::byte> work) noexcept {
    if (bits(csd, 125, 122) < 4)
      return reloco::unexpected(error::unsupported_operation);
    RELOCO_RETURN_IF_ERROR(host_.set_bus(info_.bus));
    RELOCO_RETURN_IF_ERROR(fetch(8, 0, work));
    const auto byte = [work](std::size_t i) noexcept { return std::to_integer<std::uint32_t>(work[i]); };
    const auto sectors = [&byte]() noexcept { return byte(212) | byte(213) << 8 | byte(214) << 16 | byte(215) << 24; };
    const std::uint32_t count = sectors();
    info_.blocks = by_blocks_ ? count : old_capacity(csd);
    info_.boot_blocks = byte(226) * 256;
    info_.rpmb_blocks = byte(168) * 256;
    info_.rpmb_atomic_blocks = (byte(166) & 0x10) != 0 ? 32 : 1; // what byte 222 says is not always true
    partition_config_ = static_cast<std::uint8_t>(byte(179));
    partition_.set(static_cast<std::uint8_t>(partition_config_ & 7));
    if (!by_blocks_)
      RELOCO_RETURN_IF_ERROR(send(16, block_size));

    constexpr std::uint8_t bus_width = 183, timing = 185;
    if ((byte(196) & 2) != 0 && host_.high_speed()) {
      RELOCO_RETURN_IF_ERROR(set_byte(timing, 1));
      info_.bus.hz = 52'000'000;
      info_.bus.high_speed = true;
      RELOCO_RETURN_IF_ERROR(host_.set_bus(info_.bus));
    }
    // Nothing tells how many lines the board has, but data arrives only if they are there.
    for (const std::uint8_t width : reloco::array<std::uint8_t, 2>{8, 4}) {
      if (width > host_.max_width())
        continue;
      RELOCO_RETURN_IF_ERROR(set_byte(bus_width, width == 8 ? 2 : 1));
      mmc_bus wide = info_.bus;
      wide.width = width;
      RELOCO_RETURN_IF_ERROR(host_.set_bus(wide));
      if (fetch(8, 0, work) && sectors() == count && byte(bus_width) == (width == 8 ? 2u : 1u)) {
        info_.bus = wide;
        return {};
      }
      recover();
    }
    RELOCO_RETURN_IF_ERROR(set_byte(bus_width, 0));
    return host_.set_bus(info_.bus);
  }

  static constexpr std::uint32_t busy_ms = 5'000;
  static constexpr std::uint8_t nowhere = 0xFF;

  const Host &host_;
  const Env &env_;
  mmc_card_info info_{};
  std::uint32_t address_ = 0;
  std::uint8_t partition_config_ = 0;
  bool by_blocks_ = false; ///< Whether commands count blocks instead of bytes.
  reloco::cell<std::uint8_t> partition_{user};
};

/** @brief A partition of an eMMC as a disk; see `mmc_card::boot_partition()`. */
template <typename Host, typename Env> class RELOCO_POINTER mmc_partition {
public:
  [[nodiscard]] std::uint64_t block_count() const noexcept { return blocks_; }
  [[nodiscard]] bool is_read_only() const noexcept { return card_.is_read_only(); }
  [[nodiscard]] reloco::result<void> try_read_blocks(std::uint64_t lba, reloco::span<std::byte> dst) const noexcept {
    return card_.read(which_, blocks_, lba, dst);
  }
  [[nodiscard]] reloco::result<void> try_write_blocks(std::uint64_t lba,
                                                      reloco::span<const std::byte> src) const noexcept {
    return card_.write(which_, blocks_, lba, src);
  }

private:
  friend class mmc_card<Host, Env>;
  mmc_partition(const mmc_card<Host, Env> &card RELOCO_LIFETIMEBOUND, std::uint8_t which, std::uint64_t blocks) noexcept
      : card_(card), blocks_(blocks), which_(which) {}

  const mmc_card<Host, Env> &card_;
  std::uint64_t blocks_;
  std::uint8_t which_;
};

/** @brief The `Transport` of `rpmb`; see `mmc_card::rpmb_port()`. */
template <typename Host, typename Env> class RELOCO_POINTER emmc_rpmb_port {
public:
  /** @brief How many frames the eMMC writes all or not at all, if the controller can send so many. */
  [[nodiscard]] std::size_t rpmb_most_written() const noexcept {
    return card_.info_.rpmb_atomic_blocks <= rpmb_most_read() ? card_.info_.rpmb_atomic_blocks : 1;
  }
  [[nodiscard]] std::size_t rpmb_most_read() const noexcept { return card_.most() / 512; }
  [[nodiscard]] reloco::result<void> rpmb_send(reloco::span<const std::byte> frame, bool reliable) noexcept {
    mmc_command c;
    c.index = 25;
    c.out = frame;
    return card_.rpmb_frames(c, reliable);
  }
  [[nodiscard]] reloco::result<void> rpmb_receive(reloco::span<std::byte> frame) noexcept {
    mmc_command c;
    c.index = 18;
    c.in = frame;
    return card_.rpmb_frames(c, false);
  }

private:
  friend class mmc_card<Host, Env>;
  explicit emmc_rpmb_port(const mmc_card<Host, Env> &card RELOCO_LIFETIMEBOUND) noexcept : card_(card) {}

  const mmc_card<Host, Env> &card_;
};

template <typename Host, typename Env>
mmc_partition<Host, Env> mmc_card<Host, Env>::boot_partition(unsigned which) const noexcept {
  return mmc_partition<Host, Env>(*this, static_cast<std::uint8_t>(1 + which % 2), which < 2 ? info_.boot_blocks : 0);
}
template <typename Host, typename Env> emmc_rpmb_port<Host, Env> mmc_card<Host, Env>::rpmb_port() const noexcept {
  return emmc_rpmb_port<Host, Env>(*this);
}

namespace detail {
/** The traits of a card and of its partitions. */
template <typename Backend> struct mmc_block_device {
  static std::size_t block_size(Backend &) noexcept { return 512; }
  static std::uint64_t block_count(Backend &b) noexcept { return b.block_count(); }
  static bool is_read_only(Backend &b) noexcept { return b.is_read_only(); }
  static reloco::result<void> try_read_blocks(Backend &b, std::uint64_t lba, reloco::span<std::byte> dst) noexcept {
    return b.try_read_blocks(lba, dst);
  }
  static reloco::result<void> try_write_blocks(Backend &b, std::uint64_t lba,
                                               reloco::span<const std::byte> src) noexcept {
    return b.try_write_blocks(lba, src);
  }
  static reloco::result<void> try_flush(Backend &) noexcept { return {}; } // written when the call returns
};
} // namespace detail
template <typename Host, typename Env>
struct block_device_traits<mmc_card<Host, Env>> : detail::mmc_block_device<mmc_card<Host, Env>> {};
template <typename Host, typename Env>
struct block_device_traits<mmc_partition<Host, Env>> : detail::mmc_block_device<mmc_partition<Host, Env>> {};

} // namespace structo::hw
