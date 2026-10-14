// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file mmc_rpmb.hpp
 * @brief `structo::sim::mmc_rpmb`: the eMMC command/response layer in front of a `structo::sim::rpmb` model. It
 * accepts the MMC commands a host driver issues to reach the RPMB partition (CMD6 partition switch, CMD8, CMD12,
 * CMD13, CMD18, CMD23, CMD25), enforces the JEDEC sequencing rules, and returns the R1 card status for each. Data
 * stages are exchanged as whole 512-byte blocks, which for RPMB are exactly `rpmb_frame`s. No bus signalling (CRC,
 * clocking, DAT lines) is modelled. See docs/sim_rpmb.md.
 *
 * @code
 * structo::sim::rpmb core;
 * (void)core.try_init({});
 * structo::sim::rpmb_frame reply_buf[32];                    // holds the pending response; >= core max_blocks frames
 * structo::sim::mmc_rpmb card(core, reply_buf);              // references `core` and `reply_buf`, owns nothing
 *
 * using structo::sim::mmc_cmd;
 * // CMD6: write EXT_CSD[179] (PARTITION_CONFIG) = 3 to select the RPMB partition.
 * (void)card.try_command({mmc_cmd::switch_, structo::sim::mmc_switch_arg(179, 3)}, {}, {});
 *
 * // Send a request: CMD23 (1 block, bit 31 = reliable write), then CMD25 with the request frame.
 * (void)card.try_command({mmc_cmd::set_block_count, 1u | structo::sim::mmc_reliable_write}, {}, {});
 * (void)card.try_command({mmc_cmd::write_multiple, 0}, {&req, 1}, {});
 * // Fetch the response: CMD23 (count), then CMD18 into response frames.
 * (void)card.try_command({mmc_cmd::set_block_count, 1}, {}, {});
 * auto r = card.try_command({mmc_cmd::read_multiple, 0}, {}, {&resp, 1});   // r->r1 is the card status
 * @endcode
 */

#include "rpmb.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/value_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief MMC command indices handled by the model. */
enum class mmc_cmd : std::uint8_t {
  go_idle_state = 0,   // `emmc_chip` only
  send_op_cond = 1,    // `emmc_chip` only
  all_send_cid = 2,    // `emmc_chip` only
  set_relative_addr = 3, // `emmc_chip` only
  switch_ = 6,
  select_card = 7,     // `emmc_chip` only
  send_ext_csd = 8,
  send_csd = 9,        // `emmc_chip` only
  send_cid = 10,       // `emmc_chip` only
  stop_transmission = 12,
  send_status = 13,
  set_blocklen = 16,   // `emmc_chip` only
  read_single = 17,    // `emmc_chip` only
  read_multiple = 18,
  set_block_count = 23,
  write_block = 24,    // `emmc_chip` only
  write_multiple = 25,
  erase_group_start = 35, // `emmc_chip` only
  erase_group_end = 36,   // `emmc_chip` only
  erase = 38,          // `emmc_chip` only
};

/** @brief A command as the host puts it on the CMD line. */
struct RELOCO_COPYABLE mmc_command {
  mmc_cmd index = mmc_cmd::send_status;
  std::uint32_t arg = 0;
};

/** @brief What the card answers. */
struct RELOCO_COPYABLE mmc_reply {
  std::uint32_t r1 = 0;     ///< R1 card status (see `mmc_status`).
  std::size_t blocks = 0;   ///< Data blocks produced (CMD18, CMD8) or consumed (CMD25).
  std::uint32_t ocr = 0;    ///< R3 (CMD1, `emmc_chip` only).
  reloco::array<std::uint32_t, 4> long_resp{}; ///< R2 (CMD2/9/10, `emmc_chip` only), most significant word first.
};

/** @brief R1 card status bits. */
namespace mmc_status {
inline constexpr std::uint32_t address_out_of_range = 1u << 31;
inline constexpr std::uint32_t address_error = 1u << 30; ///< ADDRESS_MISALIGN
inline constexpr std::uint32_t block_len_error = 1u << 29;
inline constexpr std::uint32_t erase_seq_error = 1u << 28;
inline constexpr std::uint32_t erase_param = 1u << 27;
inline constexpr std::uint32_t illegal_command = 1u << 22;
inline constexpr std::uint32_t card_error = 1u << 19;
inline constexpr std::uint32_t ready_for_data = 1u << 8;
inline constexpr std::uint32_t switch_error = 1u << 7;
inline constexpr std::uint32_t state_idle = 0u << 9; ///< `CURRENT_STATE` values (bits 12:9).
inline constexpr std::uint32_t state_ready = 1u << 9;
inline constexpr std::uint32_t state_ident = 2u << 9;
inline constexpr std::uint32_t state_stby = 3u << 9;
inline constexpr std::uint32_t state_tran = 4u << 9;
inline constexpr std::uint32_t error_mask = address_out_of_range | erase_seq_error | erase_param | address_error | block_len_error | illegal_command | card_error | switch_error;
} // namespace mmc_status

inline constexpr std::uint32_t mmc_reliable_write = 1u << 31; ///< CMD23 argument: reliable-write request.

inline constexpr std::size_t mmc_ext_csd_rpmb_size_mult = 168;
inline constexpr std::size_t mmc_ext_csd_partition_config = 179;
inline constexpr std::size_t mmc_ext_csd_rel_wr_sec_c = 222;
inline constexpr std::uint32_t mmc_partition_rpmb = 3;

/** @brief CMD6 argument for "write byte": EXT_CSD[@p index] = @p value. */
[[nodiscard]] constexpr std::uint32_t mmc_switch_arg(std::uint32_t index, std::uint32_t value) noexcept {
  return (3u << 24) | ((index & 0xffu) << 16) | ((value & 0xffu) << 8);
}

/** @brief eMMC command layer over an `rpmb` model. Holds a reference to it; not copyable. */
class RELOCO_POINTER mmc_rpmb {
public:
  /** @brief @p reply_buffer stores the response between the CMD25 and CMD18 stages; it should hold at least
   * `core.max_blocks()` frames (a longer response then fails the CMD25 with `card_error`). */
  mmc_rpmb(rpmb &core RELOCO_LIFETIMEBOUND, reloco::span<rpmb_frame> reply_buffer RELOCO_LIFETIMEBOUND) noexcept
      : core_(core), reply_(reply_buffer) {}
  mmc_rpmb(const mmc_rpmb &) = delete;
  mmc_rpmb &operator=(const mmc_rpmb &) = delete;

  /** @brief Currently selected partition (`PARTITION_CONFIG[2:0]`): 0 = user area, 3 = RPMB. */
  [[nodiscard]] std::uint32_t partition() const noexcept { return partition_config_ & 7u; }

  /** @brief Executes one command. @p data_in carries the blocks of a write data stage (CMD25), @p data_out receives
   * blocks of a read data stage (CMD18, CMD8).
   *
   * Protocol violations (wrong partition, missing CMD23, no reliable-write bit, block-count mismatch, data span
   * too small, unknown command) are reported in the returned R1 (`illegal_command`, `block_len_error`,
   * `card_error`, `switch_error`), as a card would; they also accumulate into the status that CMD13 returns and
   * clears. The `result` fails only for `not_initialized` (the underlying `rpmb` has no storage) or `io_error`
   * (HMAC backend failure). */
  [[nodiscard]] reloco::result<mmc_reply> try_command(const mmc_command &cmd, reloco::span<const rpmb_frame> data_in,
                                                      reloco::span<rpmb_frame> data_out) noexcept {
    if (core_->block_count() == 0)
      return reloco::unexpected(reloco::error::not_initialized);
    mmc_reply rep{};
    rep.r1 = mmc_status::ready_for_data | mmc_status::state_tran;
    std::uint32_t err = 0;
    switch (cmd.index) {
    case mmc_cmd::switch_:
      err = do_switch(cmd.arg);
      break;
    case mmc_cmd::send_ext_csd:
      err = do_ext_csd(data_out, rep);
      break;
    case mmc_cmd::stop_transmission:
      block_count_valid_ = false;
      break;
    case mmc_cmd::send_status:
      rep.r1 |= sticky_;
      sticky_ = 0;
      return rep;
    case mmc_cmd::set_block_count:
      err = do_set_count(cmd.arg);
      break;
    case mmc_cmd::write_multiple: {
      auto r = do_write(data_in, rep);
      if (!r)
        return reloco::unexpected(r.error());
      err = *r;
      break;
    }
    case mmc_cmd::read_multiple:
      err = do_read(data_out, rep);
      break;
    case mmc_cmd::go_idle_state:
    case mmc_cmd::send_op_cond:
    case mmc_cmd::all_send_cid:
    case mmc_cmd::set_relative_addr:
    case mmc_cmd::select_card:
    case mmc_cmd::send_csd:
    case mmc_cmd::send_cid:
    case mmc_cmd::set_blocklen:
    case mmc_cmd::read_single:
    case mmc_cmd::write_block:
    case mmc_cmd::erase_group_start:
    case mmc_cmd::erase_group_end:
    case mmc_cmd::erase:
      err = mmc_status::illegal_command; // only modelled by `emmc_chip`
      break;
    }
    sticky_ |= err;
    rep.r1 |= err;
    return rep;
  }

private:
  [[nodiscard]] bool rpmb_selected() const noexcept { return partition() == mmc_partition_rpmb; }

  [[nodiscard]] std::uint32_t do_switch(std::uint32_t arg) noexcept {
    const std::uint32_t access = (arg >> 24) & 3u;
    const std::uint32_t index = (arg >> 16) & 0xffu;
    const std::uint32_t value = (arg >> 8) & 0xffu;
    if (access != 3u)
      return mmc_status::switch_error; // only "write byte" is modelled
    if (index == mmc_ext_csd_partition_config) {
      const std::uint32_t part = value & 7u;
      if (part != 0 && part != mmc_partition_rpmb)
        return mmc_status::switch_error; // boot/GP partitions don't exist here
      partition_config_ = value;
      block_count_valid_ = false;
      reply_valid_ = false;
    }
    return 0;
  }

  [[nodiscard]] std::uint32_t do_ext_csd(reloco::span<rpmb_frame> out, mmc_reply &rep) const noexcept {
    if (out.size() < 1)
      return mmc_status::block_len_error;
    out[0] = rpmb_frame{};
    std::size_t mult = core_->size_bytes() / (128 * 1024);
    mult = mult == 0 ? 1 : (mult > 128 ? 128 : mult);
    out[0].bytes[mmc_ext_csd_rpmb_size_mult] = static_cast<std::uint8_t>(mult & 0xffu);
    out[0].bytes[mmc_ext_csd_partition_config] = static_cast<std::uint8_t>(partition_config_ & 0xffu);
    out[0].bytes[mmc_ext_csd_rel_wr_sec_c] = static_cast<std::uint8_t>(core_->max_blocks() > 255 ? 255u : (core_->max_blocks() & 0xffu));
    rep.blocks = 1;
    return 0;
  }

  [[nodiscard]] std::uint32_t do_set_count(std::uint32_t arg) noexcept {
    if (!rpmb_selected())
      return mmc_status::illegal_command;
    const std::uint32_t n = arg & 0xffffu;
    if (n == 0)
      return mmc_status::block_len_error;
    block_count_ = n;
    reliable_ = (arg & mmc_reliable_write) != 0;
    block_count_valid_ = true;
    return 0;
  }

  [[nodiscard]] reloco::result<std::uint32_t> do_write(reloco::span<const rpmb_frame> in, mmc_reply &rep) noexcept {
    if (!rpmb_selected() || !block_count_valid_)
      return std::uint32_t{mmc_status::illegal_command};
    const bool reliable = reliable_;
    const std::size_t n = block_count_;
    block_count_valid_ = false; // CMD23 applies to the next data command only
    if (!reliable)
      return std::uint32_t{mmc_status::card_error}; // RPMB writes must be reliable writes
    if (in.size() < n)
      return std::uint32_t{mmc_status::block_len_error};
    reply_valid_ = false;
    auto got = core_->transact(in.subspan(0, n), reply_);
    rep.blocks = n;
    if (!got) {
      if (got.error() == reloco::error::io_error)
        return reloco::unexpected(got.error());
      return std::uint32_t{mmc_status::card_error}; // malformed request or reply buffer too small
    }
    reply_count_ = *got;
    reply_valid_ = reply_count_ != 0;
    return std::uint32_t{0};
  }

  [[nodiscard]] std::uint32_t do_read(reloco::span<rpmb_frame> out, mmc_reply &rep) noexcept {
    if (!rpmb_selected() || !block_count_valid_)
      return mmc_status::illegal_command;
    const std::size_t n = block_count_;
    block_count_valid_ = false;
    if (!reply_valid_)
      return mmc_status::card_error; // nothing was requested
    if (n != reply_count_ || out.size() < n)
      return mmc_status::block_len_error;
    for (std::size_t i = 0; i < n; ++i)
      out[i] = reply_[i];
    reply_valid_ = false;
    rep.blocks = n;
    return 0;
  }

  reloco::value_ref<rpmb> core_;
  reloco::span<rpmb_frame> reply_;
  std::size_t reply_count_ = 0;
  std::size_t block_count_ = 0;
  std::uint32_t partition_config_ = 0;
  std::uint32_t sticky_ = 0;
  bool reliable_ = false;
  bool block_count_valid_ = false;
  bool reply_valid_ = false;
};

} // namespace structo::sim
