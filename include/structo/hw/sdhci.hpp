// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file sdhci.hpp
 * @brief `structo::hw::sdhci<Env>`: the standard SD host controller (SDHCI), which PCs and most SoCs have for SD cards
 * and eMMC.
 *
 * @code
 * struct my_env {
 *   std::uint64_t now_ms() const noexcept; // any monotonic millisecond clock
 *   void barrier() const noexcept;         // orders memory and register accesses, for the controller too
 *   void relax() const noexcept;           // while polling
 * };
 *
 * structo::hw::sdhci<my_env> host(regs, env, dma); // dma: a dma_region of dma_bytes(), below 4 GiB
 * RELOCO_RETURN_IF_ERROR(host.start());
 * RELOCO_ASSIGN_OR_RETURN(auto card, structo::hw::mmc_card<...>::try_open(host, env, work)); // mmc_card.hpp
 * @endcode
 *
 * Without a `dma_region`, the CPU copies all data through a register: slower, but nothing needs to be coherent. That is
 * also what happens if the controller has no ADMA2.
 *
 * Everything is polled. All registers are accessed as 32-bit words, since some SoCs allow nothing else. On PCI, it is
 * class 0x0805, with the registers in BAR 0; set `pci::command::bus_master` for DMA.
 *
 * Some SoCs need more than the standard, such as a clock from elsewhere (`sdhci_options::input_hz`), or delays that
 * are to be tuned. Not supported: 1.8 V signalling, with it UHS-I and HS200; and SDIO interrupts.
 */

#include "detail/register_window.hpp"
#include "mmc_host.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/dma_region.hpp>
#include <structo/io_space_ref.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::hw {

struct sdhci_options {
  std::uint32_t input_hz = 0;        ///< The controller's clock; 0 for what it says itself.
  std::uint8_t max_width = 8;        ///< The data lines the board has. 8 are used only if the controller has them.
  bool card_detect = true;           ///< Whether the board tells the controller that a card is there.
  bool write_protect = true;         ///< Whether it tells the position of a card's switch.
  std::uint32_t max_blocks = 0xFFFF; ///< In one command. 1 for controllers that fail with more; or what they can do.
  std::uint32_t timeout_ms = 1'000;  ///< Without progress, besides that of a command.
};

template <typename Env, typename Space = device_io_space> class RELOCO_POINTER sdhci {
public:
  /** @brief The size of a `dma_region` for transfers of @p transfer bytes: a multiple of 512, up to 1 MiB. */
  [[nodiscard]] static constexpr std::size_t dma_bytes(std::size_t transfer = 64 * 1024) noexcept {
    return table_size + transfer;
  }

  sdhci(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND,
        dma_region dma RELOCO_LIFETIMEBOUND = {}, const sdhci_options &opts = {}) noexcept
      : regs_(regs, env), dma_(dma), opts_(opts) {}

  /** @brief Resets the controller, and turns the card's power off and on. */
  [[nodiscard]] reloco::result<void> start() noexcept {
    RELOCO_RETURN_IF_ERROR(reset(reset_all));
    RELOCO_ASSIGN_OR_RETURN(caps_, regs_.get(capabilities));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t version, regs_.get(slot_status));
    version_ = static_cast<std::uint8_t>((version >> 16) & 0xFF);
    input_hz_ = opts_.input_hz != 0 ? opts_.input_hz : ((caps_ >> 8) & (version_ >= 2 ? 0xFF : 0x3F)) * 1'000'000;
    if (caps_ == 0xFFFF'FFFF || input_hz_ == 0)
      return reloco::unexpected(error::not_found);
    RELOCO_RETURN_IF_ERROR(prepare_dma());

    RELOCO_RETURN_IF_ERROR(regs_.put(host_control, 0));
    pause(5);
    const std::uint32_t volts = (caps_ & (1u << 24)) != 0 ? 7u : (caps_ & (1u << 25)) != 0 ? 6u : 5u; // 3.3, 3, 1.8
    RELOCO_RETURN_IF_ERROR(regs_.put(host_control, volts << 9));
    RELOCO_RETURN_IF_ERROR(regs_.put(host_control, volts << 9 | power_on | (use_dma_ ? adma2 : 0)));
    pause(5);
    RELOCO_RETURN_IF_ERROR(regs_.put(signal_enable, 0));
    return regs_.put(status_enable, 0x03FF'003B);
  }

  /** @brief Turns off the clock and the card's power. */
  [[nodiscard]] reloco::result<void> stop() noexcept {
    RELOCO_RETURN_IF_ERROR(reset(reset_all));
    return regs_.put(host_control, 0);
  }

  /** @brief Whether there is a card; `true` if the controller cannot know. */
  [[nodiscard]] reloco::result<bool> card_present() const noexcept {
    if (!opts_.card_detect || (caps_ >> 30) == 1) // 1: a chip that is soldered in
      return true;
    const auto s =
        regs_.wait(present_state, [](std::uint32_t v) noexcept { return (v & (1u << 17)) != 0; }, opts_.timeout_ms);
    if (!s)
      return reloco::unexpected(s.error());
    return (*s & (1u << 16)) != 0;
  }

  /** @brief Whether data goes by DMA. */
  [[nodiscard]] bool uses_dma() const noexcept { return use_dma_; }

  // ---- for mmc_card ----

  [[nodiscard]] std::uint32_t voltages() const noexcept {
    return ((caps_ & (1u << 24)) != 0 ? 3u << 20 : 0u) | ((caps_ & (1u << 25)) != 0 ? 3u << 17 : 0u) |
           ((caps_ & (1u << 26)) != 0 ? 1u << 7 : 0u);
  }
  [[nodiscard]] unsigned max_width() const noexcept {
    const unsigned own = (caps_ & (1u << 18)) != 0 ? 8 : 4;
    return own < opts_.max_width ? own : opts_.max_width;
  }
  [[nodiscard]] bool high_speed() const noexcept { return (caps_ & (1u << 21)) != 0; }
  [[nodiscard]] std::size_t max_transfer() const noexcept {
    const std::size_t own = use_dma_ ? transfer_size_ : 0xFFFF * 512u;
    return std::min(own, std::size_t{std::clamp<std::uint32_t>(opts_.max_blocks, 1, 0xFFFF)} * 512u);
  }
  [[nodiscard]] bool write_protected() const noexcept {
    if (!opts_.write_protect || (caps_ >> 30) == 1)
      return false;
    const auto s = regs_.get(present_state);
    return s && (*s & (1u << 19)) == 0;
  }

  [[nodiscard]] reloco::result<void> set_bus(const mmc_bus &bus) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(std::uint32_t clock, regs_.get(clock_control));
    RELOCO_RETURN_IF_ERROR(regs_.put(clock_control, clock & ~4u)); // off, while it changes
    clock &= ~0xFFFFu;
    RELOCO_RETURN_IF_ERROR(regs_.put(clock_control, clock));

    RELOCO_ASSIGN_OR_RETURN(std::uint32_t control, regs_.get(host_control));
    control &= ~(four_lines | eight_lines | fast);
    control |= bus.width == 8 ? eight_lines : bus.width == 4 ? four_lines : 0;
    RELOCO_RETURN_IF_ERROR(regs_.put(host_control, control | (bus.high_speed ? fast : 0)));

    clock = (clock & ~(0xFu << 16)) | 0xEu << 16; // the longest timeout there is
    clock |= divider(bus.hz) | 1;
    RELOCO_RETURN_IF_ERROR(regs_.put(clock_control, clock));
    RELOCO_RETURN_IF_ERROR(
        regs_.wait(clock_control, [](std::uint32_t v) noexcept { return (v & 2) != 0; }, opts_.timeout_ms));
    return regs_.put(clock_control, clock | 4);
  }

  [[nodiscard]] reloco::result<mmc_response> execute(const mmc_command &c) const noexcept {
    const auto r = run(c);
    if (!r) {
      (void)reset(reset_command);
      (void)reset(reset_data);
    }
    return r;
  }

private:
  using error = reloco::error;

  static constexpr std::uint64_t block = 0x04, argument = 0x08, command = 0x0C, response = 0x10, data_port = 0x20,
                                 present_state = 0x24, host_control = 0x28, clock_control = 0x2C, status = 0x30,
                                 status_enable = 0x34, signal_enable = 0x38, capabilities = 0x40, adma_address = 0x58,
                                 slot_status = 0xFC;
  static constexpr std::uint32_t reset_all = 1u << 24, reset_command = 1u << 25, reset_data = 1u << 26;
  static constexpr std::uint32_t four_lines = 1u << 1, fast = 1u << 2, adma2 = 2u << 3, eight_lines = 1u << 5,
                                 power_on = 1u << 8;
  static constexpr std::uint32_t command_done = 1u << 0, transfer_done = 1u << 1, can_write = 1u << 4,
                                 can_read = 1u << 5;
  static constexpr std::uint32_t command_timeout = 1u << 16, data_timeout = 1u << 20;
  // DMA: descriptors of 8 bytes, each for up to 32 KiB.
  static constexpr std::size_t table_size = 256, piece = 0x8000;

  void pause(std::uint32_t ms) const noexcept {
    const std::uint64_t start = regs_.env().now_ms();
    while (regs_.env().now_ms() - start <= ms)
      regs_.env().relax();
  }
  [[nodiscard]] reloco::result<void> reset(std::uint32_t what) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t clock, regs_.get(clock_control));
    RELOCO_RETURN_IF_ERROR(regs_.put(clock_control, what == reset_all ? what : clock | what));
    RELOCO_RETURN_IF_ERROR(
        regs_.wait(clock_control, [what](std::uint32_t v) noexcept { return (v & what) == 0; }, opts_.timeout_ms));
    return {};
  }

  [[nodiscard]] reloco::result<void> prepare_dma() noexcept {
    use_dma_ = false;
    if (dma_.size() == 0 || (caps_ & (1u << 19)) == 0)
      return {};
    dma_region rest = dma_;
    RELOCO_ASSIGN_OR_RETURN(table_, rest.take_front(table_size, 8));
    transfer_size_ = std::min(rest.size() / 512 * 512, table_size / 8 * piece);
    if (transfer_size_ == 0 || rest.bus() % 4 != 0 ||
        reloco::saturating_sum(rest.bus(), transfer_size_) > 0x1'0000'0000)
      return reloco::unexpected(error::invalid_argument);
    buffer_ = rest;
    use_dma_ = true;
    return {};
  }

  /** The bits of the clock register for @p hz at most. */
  [[nodiscard]] std::uint32_t divider(std::uint32_t hz) const noexcept {
    if (version_ >= 2) { // twice any number up to 1023
      std::uint32_t n = 0;
      if (hz < input_hz_)
        n = std::min<std::uint32_t>((input_hz_ - 1) / hz / 2 + 1, 1023);
      return (n & 0xFF) << 8 | (n >> 8) << 6;
    }
    std::uint32_t n = 0; // twice a power of 2 up to 128
    while (n < 128 && input_hz_ / (n == 0 ? 1 : 2 * n) > hz)
      n = n == 0 ? 1 : n * 2;
    return n << 8;
  }

  /** Waits for @p flags, acknowledges them, and reports errors. */
  [[nodiscard]] reloco::result<void> wait(std::uint32_t flags, std::uint32_t timeout_ms) const noexcept {
    const auto s =
        regs_.wait(status, [flags](std::uint32_t v) noexcept { return (v & (flags | 0xFFFF'8000)) != 0; }, timeout_ms);
    if (!s)
      return reloco::unexpected(s.error());
    std::uint32_t wrong = *s & 0xFFFF'0000;
    if (flags == transfer_done && (*s & transfer_done) != 0)
      wrong &= ~data_timeout; // the end came just in time
    if (wrong == 0)
      return regs_.put(status, flags);
    (void)regs_.put(status, *s);
    return reloco::unexpected((wrong & (command_timeout | data_timeout)) != 0 ? error::timed_out : error::io_error);
  }

  [[nodiscard]] reloco::result<mmc_response> run(const mmc_command &c) const noexcept {
    const std::size_t size = c.data_size();
    if (size != 0 && (!c.in.empty() == !c.out.empty() || c.block_size == 0 || c.block_size > 2048 ||
                      c.block_size % 4 != 0 || size % c.block_size != 0 || size / c.block_size > 0xFFFF ||
                      (use_dma_ && size > transfer_size_) || (!c.multiple && size != c.block_size)))
      return reloco::unexpected(error::invalid_argument);
    const bool busy = c.reply == mmc_reply::r1_busy;
    const std::uint32_t lines = size != 0 || busy ? 3 : 1;
    RELOCO_RETURN_IF_ERROR(
        regs_.wait(present_state, [lines](std::uint32_t v) noexcept { return (v & lines) == 0; }, c.timeout_ms));
    RELOCO_RETURN_IF_ERROR(regs_.put(status, 0xFFFF'FFFF));

    std::uint32_t mode = 0;
    if (size != 0) {
      mode = (use_dma_ ? 1u : 0u) | 1u << 1 | (c.stop ? 1u << 2 : 0u) | (c.in.empty() ? 0u : 1u << 4) |
             (c.multiple ? 1u << 5 : 0u);
      RELOCO_RETURN_IF_ERROR(
          regs_.put(block, static_cast<std::uint32_t>(size / c.block_size) << 16 | 7u << 12 | c.block_size));
      if (use_dma_)
        RELOCO_RETURN_IF_ERROR(start_dma(c));
    }
    std::uint32_t code = std::uint32_t{c.index} << 8 | (size != 0 ? 1u << 5 : 0u);
    switch (c.reply) {
    case mmc_reply::none:
      break;
    case mmc_reply::r1:
      code |= 2 | 1u << 3 | 1u << 4; // with checks of the checksum and the index
      break;
    case mmc_reply::r1_busy:
      code |= 3 | 1u << 3 | 1u << 4;
      break;
    case mmc_reply::r2:
      code |= 1 | 1u << 3;
      break;
    case mmc_reply::r3:
      code |= 2;
      break;
    }
    if (c.index == 12)
      code |= 3u << 6; // may interrupt data
    RELOCO_RETURN_IF_ERROR(regs_.put(argument, c.argument));
    RELOCO_RETURN_IF_ERROR(regs_.put(command, code << 16 | mode));
    RELOCO_RETURN_IF_ERROR(wait(command_done, opts_.timeout_ms));
    RELOCO_ASSIGN_OR_RETURN(const mmc_response out, read_response(c.reply));

    if (size != 0 && c.reply == mmc_reply::r1)
      RELOCO_RETURN_IF_ERROR(mmc_check_status(out.words[0])); // no data comes
    if (size != 0 && !use_dma_)
      RELOCO_RETURN_IF_ERROR(copy(c));
    if (size != 0 || busy)
      RELOCO_RETURN_IF_ERROR(wait(transfer_done, c.timeout_ms));
    if (use_dma_ && !c.in.empty()) {
      regs_.env().barrier();
      buffer_.read(0, bytes_of(c.in));
    }
    return out;
  }

  [[nodiscard]] reloco::result<mmc_response> read_response(mmc_reply kind) const noexcept {
    mmc_response out;
    if (kind == mmc_reply::none)
      return out;
    if (kind != mmc_reply::r2) {
      RELOCO_ASSIGN_OR_RETURN(out.words[0], regs_.get(response));
      return out;
    }
    std::uint32_t below = 0; // the registers leave out the lowest 8 bits, which are the checksum
    for (std::size_t i = 0; i < 4; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, regs_.get(response + 4 * i));
      out.words[3 - i] = v << 8 | below;
      below = v >> 24;
    }
    return out;
  }

  [[nodiscard]] static reloco::span<std::uint8_t> bytes_of(reloco::span<std::byte> s RELOCO_LIFETIMEBOUND) noexcept {
    return s.template cast_to<std::uint8_t>();
  }

  [[nodiscard]] reloco::result<void> start_dma(const mmc_command &c) const noexcept {
    const std::size_t size = c.data_size();
    if (!c.out.empty())
      buffer_.write(0, c.out.template cast_to<const std::uint8_t>());
    for (std::size_t at = 0, i = 0; at < size; at += piece, i += 8) {
      const std::size_t n = std::min(size - at, piece);
      const std::uint32_t last = at + n == size ? 2 : 0;
      table_.template store_le<std::uint32_t>(i, static_cast<std::uint32_t>(n) << 16 | 0x21 | last);
      table_.template store_le<std::uint32_t>(i + 4, static_cast<std::uint32_t>(buffer_.bus_at(at)));
    }
    regs_.env().barrier();
    RELOCO_RETURN_IF_ERROR(regs_.put(adma_address, static_cast<std::uint32_t>(table_.bus())));
    if ((caps_ & (1u << 28)) != 0)
      return regs_.put(adma_address + 4, 0);
    return {};
  }

  /** Data through the register, one block after the other. */
  [[nodiscard]] reloco::result<void> copy(const mmc_command &c) const noexcept {
    const std::size_t size = c.data_size();
    for (std::size_t at = 0; at < size; at += c.block_size) {
      RELOCO_RETURN_IF_ERROR(wait(c.in.empty() ? can_write : can_read, c.timeout_ms));
      for (std::size_t i = at; i < at + c.block_size; i += 4) {
        std::uint32_t v = 0;
        if (c.in.empty()) {
          for (std::size_t b = 0; b < 4; ++b)
            v |= std::to_integer<std::uint32_t>(c.out[i + b]) << (8 * b);
          RELOCO_RETURN_IF_ERROR(regs_.put(data_port, v));
        } else {
          RELOCO_ASSIGN_OR_RETURN(v, regs_.get(data_port));
          for (std::size_t b = 0; b < 4; ++b, v >>= 8)
            c.in[i + b] = static_cast<std::byte>(v & 0xFF);
        }
      }
    }
    return {};
  }

  detail::register_window<std::uint32_t, Env, Space> regs_;
  dma_region dma_;
  dma_region table_{};
  dma_region buffer_{};
  sdhci_options opts_;
  std::size_t transfer_size_ = 0;
  std::uint32_t caps_ = 0;
  std::uint32_t input_hz_ = 0;
  std::uint8_t version_ = 0;
  bool use_dma_ = false;
};

} // namespace structo::hw
