// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file emmc_chip.hpp
 * @brief `structo::sim::emmc_chip`: command-level model of a complete eMMC device: identification state machine
 * (CMD0/1/2/3/7/9/10/13), CID/CSD/EXT_CSD, a user data area, two boot partitions and an RPMB partition backed by
 * `structo::sim::rpmb`. Commands are executed instantaneously; there is no bus signalling (CRC, clocking, DAT
 * lines, busy). Data stages are byte spans of whole 512-byte blocks. Backing memory for every area is provided by
 * the caller. Sector addressing (high-capacity) only. See docs/sim_rpmb.md.
 *
 * @code
 * static std::uint8_t user[4 * 1024 * 1024], boot_a[128 * 1024], boot_b[128 * 1024], rpmb_mem[128 * 1024];
 * static structo::sim::rpmb_frame req_buf[32], resp_buf[32];       // RPMB request / response staging
 *
 * structo::sim::emmc_chip chip;
 * structo::sim::emmc_chip_config cfg;
 * cfg.user = user;                 // user data area (size rounded down to 512-byte blocks)
 * cfg.boot = {boot_a, boot_b};     // optional boot partitions: both equal-sized, or both empty
 * cfg.rpmb_storage = rpmb_mem;     // RPMB partition
 * cfg.rpmb_request = req_buf;      // >= rpmb_max_blocks frames each
 * cfg.rpmb_reply = resp_buf;
 * (void)chip.try_init(cfg);
 *
 * using structo::sim::mmc_cmd;
 * (void)chip.try_command({mmc_cmd::go_idle_state, 0}, {}, {});
 * auto op = chip.try_command({mmc_cmd::send_op_cond, 0x40ff8080}, {}, {});   // op->ocr
 * (void)chip.try_command({mmc_cmd::all_send_cid, 0}, {}, {});                // op->long_resp = CID
 * (void)chip.try_command({mmc_cmd::set_relative_addr, 1u << 16}, {}, {});    // RCA = 1
 * (void)chip.try_command({mmc_cmd::select_card, 1u << 16}, {}, {});          // -> transfer state
 * (void)chip.try_command({mmc_cmd::write_block, 100}, block_512_bytes, {});  // user block 100
 * @endcode
 */

#include "mmc_rpmb.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

inline constexpr std::size_t emmc_block_size = 512;
inline constexpr std::size_t emmc_ext_csd_bus_width = 183;
inline constexpr std::size_t emmc_ext_csd_hs_timing = 185;
inline constexpr std::size_t emmc_ext_csd_boot_size_mult = 226;
inline constexpr std::size_t emmc_ext_csd_sec_count = 212;
inline constexpr std::size_t emmc_ext_csd_rev = 192;

/** @brief Card identification fields; `make_emmc_cid` packs them into the 16 CID bytes. */
struct emmc_cid_fields {
  std::uint8_t manufacturer_id = 0x15;
  std::uint8_t oem_id = 0x01;
  reloco::array<char, 6> product_name{{'S', 'I', 'M', 'M', 'M', 'C'}};
  std::uint8_t revision = 0x10;
  std::uint32_t serial = 0x1234'5678;
  std::uint8_t manufacture_date = 0x5a; ///< MDT byte (month/year encoding of your choice).
};

/** @brief Caller-provided memory and parameters. All spans must outlive the chip. */
struct RELOCO_POINTER emmc_chip_config {
  reloco::span<std::uint8_t> user;                       ///< User data area, at least one block.
  reloco::array<reloco::span<std::uint8_t>, 2> boot{};   ///< Boot partitions 1 and 2: both equal-sized or both empty.
  reloco::span<std::uint8_t> rpmb_storage;               ///< RPMB partition store (see `rpmb::try_init`).
  reloco::span<rpmb_frame> rpmb_request;                 ///< Staging for request frames, >= `rpmb_max_blocks`.
  reloco::span<rpmb_frame> rpmb_reply;                   ///< Staging for the response, >= `rpmb_max_blocks`.
  std::size_t rpmb_max_blocks = 32;
  emmc_cid_fields cid{};
};

/** @brief Packs @p f into the 16-byte CID register image (byte 0 = bits 127:120). */
[[nodiscard]] constexpr reloco::array<std::uint8_t, 16> make_emmc_cid(const emmc_cid_fields &f) noexcept {
  reloco::array<std::uint8_t, 16> c{};
  c[0] = f.manufacturer_id;
  c[1] = 0x01; // CBX: BGA
  c[2] = f.oem_id;
  for (std::size_t i = 0; i < 6; ++i)
    c[3 + i] = static_cast<std::uint8_t>(static_cast<unsigned char>(f.product_name[i]));
  c[9] = f.revision;
  c[10] = static_cast<std::uint8_t>((f.serial >> 24) & 0xffu);
  c[11] = static_cast<std::uint8_t>((f.serial >> 16) & 0xffu);
  c[12] = static_cast<std::uint8_t>((f.serial >> 8) & 0xffu);
  c[13] = static_cast<std::uint8_t>(f.serial & 0xffu);
  c[14] = f.manufacture_date;
  c[15] = 0x01; // CRC7 not modelled; end bit
  return c;
}

/** @brief Card state (`CURRENT_STATE`); programming/data states are not observable (instant commands). */
enum class emmc_state : std::uint8_t { idle = 0, ready = 1, ident = 2, stby = 3, tran = 4 };

/** @brief eMMC model with RPMB. Owns its `rpmb` core; neither copyable nor movable. Call `try_init()` first. */
class RELOCO_OWNER emmc_chip {
public:
  emmc_chip() noexcept = default;
  emmc_chip(const emmc_chip &) = delete;
  emmc_chip &operator=(const emmc_chip &) = delete;
  emmc_chip(emmc_chip &&) = delete;
  emmc_chip &operator=(emmc_chip &&) = delete;

  /** @brief Binds the memory, zeroes it, builds CID/CSD/EXT_CSD and enters the idle state. Fails with
   * `invalid_argument` for an empty user area, unequal or half-present boot partitions, RPMB staging smaller than
   * `rpmb_max_blocks`, or whatever `rpmb::try_init` rejects. */
  [[nodiscard]] reloco::result<void> try_init(const emmc_chip_config &cfg) noexcept {
    const std::size_t ublocks = cfg.user.size() / emmc_block_size;
    const std::size_t b0 = cfg.boot[0].size() / emmc_block_size;
    const std::size_t b1 = cfg.boot[1].size() / emmc_block_size;
    if (ublocks == 0 || b0 != b1 || cfg.rpmb_request.size() < cfg.rpmb_max_blocks ||
        cfg.rpmb_reply.size() < cfg.rpmb_max_blocks)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (const auto r = rpmb_.try_init(cfg.rpmb_storage, rpmb_config{cfg.rpmb_max_blocks}); !r)
      return r;
    user_ = cfg.user.subspan(0, ublocks * emmc_block_size);
    boot_[0] = cfg.boot[0].subspan(0, b0 * emmc_block_size);
    boot_[1] = cfg.boot[1].subspan(0, b1 * emmc_block_size);
    req_ = cfg.rpmb_request;
    reply_ = cfg.rpmb_reply;
    user_.fill(0);
    for (const reloco::span<std::uint8_t> boot : boot_)
      boot.fill(0);
    cid_ = make_emmc_cid(cfg.cid);
    build_csd(ublocks);
    build_ext_csd(ublocks, b0);
    configured_ = true;
    reset_state();
    return {};
  }

  /** @brief The embedded RPMB core, for simulator back doors (`try_set_key`, `try_peek`, fault injection...). */
  [[nodiscard]] rpmb &rpmb_core() & noexcept RELOCO_LIFETIMEBOUND { return rpmb_; }
  [[nodiscard]] rpmb &rpmb_core() && = delete;

  [[nodiscard]] emmc_state state() const noexcept { return state_; }
  [[nodiscard]] std::uint32_t rca() const noexcept { return rca_; }
  /** @brief Partition selected by `PARTITION_CONFIG[2:0]`: 0 user, 1/2 boot, 3 RPMB. */
  [[nodiscard]] std::uint32_t partition() const noexcept { return ext_[179] & 7u; }
  [[nodiscard]] std::size_t user_blocks() const noexcept { return user_.size() / emmc_block_size; }
  [[nodiscard]] std::size_t boot_blocks() const noexcept { return boot_[0].size() / emmc_block_size; }
  /** @brief `EXT_CSD[183]` (0 = 1-bit, 1 = 4-bit, 2 = 8-bit, ...). */
  [[nodiscard]] std::uint32_t bus_width() const noexcept { return ext_[emmc_ext_csd_bus_width]; }
  /** @brief `EXT_CSD[185]`. */
  [[nodiscard]] std::uint32_t hs_timing() const noexcept { return ext_[emmc_ext_csd_hs_timing]; }

  /** @brief Executes one command. @p data_in is the data stage of a write, @p data_out receives the data of a read
   * and of CMD8 (whole 512-byte blocks).
   *
   * Protocol violations (command invalid in the current state, bad argument, missing CMD23 where required,
   * address out of range, short data span, ...) are reported in the returned R1 error bits and accumulate into the
   * status that CMD13 returns and clears. `R1.CURRENT_STATE` shows the state the card was in when the command
   * arrived. The result fails only with `not_initialized` or `io_error` (HMAC backend failure).
   *
   * Without CMD23, a multi-block transfer takes its length from the data span (the open-ended transfer a CMD12
   * would stop on real hardware). */
  [[nodiscard]] reloco::result<mmc_reply> try_command(const mmc_command &cmd, reloco::span<const std::uint8_t> data_in,
                                                      reloco::span<std::uint8_t> data_out) noexcept {
    if (!configured_)
      return reloco::unexpected(reloco::error::not_initialized);
    mmc_reply rep{};
    const emmc_state before = state_;
    std::uint32_t err = 0;
    bool ok_status = true;
    switch (cmd.index) {
    case mmc_cmd::go_idle_state:
      reset_state();
      break;
    case mmc_cmd::send_op_cond:
      err = do_op_cond(rep);
      break;
    case mmc_cmd::all_send_cid:
      err =
          state_ == emmc_state::ready ? advance(state_, emmc_state::ident, 0, rep, cid_) : mmc_status::illegal_command;
      break;
    case mmc_cmd::set_relative_addr:
      err = do_set_rca(cmd.arg);
      break;
    case mmc_cmd::select_card:
      err = do_select(cmd.arg);
      break;
    case mmc_cmd::send_csd:
      err = do_id_read(cmd.arg, csd_, rep);
      break;
    case mmc_cmd::send_cid:
      err = do_id_read(cmd.arg, cid_, rep);
      break;
    case mmc_cmd::send_status:
      err = do_status(cmd.arg, rep);
      ok_status = false;
      break;
    case mmc_cmd::switch_:
      err = in_tran() ? do_switch(cmd.arg) : mmc_status::illegal_command;
      break;
    case mmc_cmd::send_ext_csd:
      err = in_tran() ? do_ext_csd(data_out, rep) : mmc_status::illegal_command;
      break;
    case mmc_cmd::stop_transmission:
      if (in_tran())
        count_valid_ = false;
      else
        err = mmc_status::illegal_command;
      break;
    case mmc_cmd::set_blocklen:
      err = !in_tran() ? mmc_status::illegal_command : (cmd.arg == emmc_block_size ? 0u : mmc_status::block_len_error);
      break;
    case mmc_cmd::set_block_count:
      err = in_tran() ? do_set_count(cmd.arg) : mmc_status::illegal_command;
      break;
    case mmc_cmd::read_single:
    case mmc_cmd::read_multiple: {
      auto r = in_tran() ? do_read(cmd, data_out, rep) : reloco::result<std::uint32_t>(mmc_status::illegal_command);
      if (!r)
        return reloco::unexpected(r.error());
      err = *r;
      break;
    }
    case mmc_cmd::write_block:
    case mmc_cmd::write_multiple: {
      auto r = in_tran() ? do_write(cmd, data_in, rep) : reloco::result<std::uint32_t>(mmc_status::illegal_command);
      if (!r)
        return reloco::unexpected(r.error());
      err = *r;
      break;
    }
    case mmc_cmd::erase_group_start:
    case mmc_cmd::erase_group_end:
    case mmc_cmd::erase:
      err = in_tran() ? do_erase(cmd) : mmc_status::illegal_command;
      break;
    }
    if (ok_status) {
      sticky_ |= err;
      rep.r1 = status_for(before) | err;
    }
    return rep;
  }

private:
  using id_t = reloco::array<std::uint8_t, 16>;
  static constexpr std::uint32_t ocr_value = 0xc0ff'8080u; // busy cleared (ready), sector mode, 1.7-3.6 V

  [[nodiscard]] bool in_tran() const noexcept { return state_ == emmc_state::tran; }
  [[nodiscard]] static std::uint32_t status_for(emmc_state s) noexcept {
    return mmc_status::ready_for_data | (static_cast<std::uint32_t>(s) << 9);
  }
  [[nodiscard]] bool rpmb_selected() const noexcept { return partition() == mmc_partition_rpmb; }

  static void put_bits(id_t &a, unsigned hi, unsigned lo, std::uint32_t v) noexcept {
    for (unsigned bit = lo; bit <= hi; ++bit) {
      const std::size_t byte = 15u - (bit / 8u);
      const std::uint32_t mask = 1u << (bit % 8u);
      const std::uint32_t cur = a[byte];
      const bool on = ((v >> (bit - lo)) & 1u) != 0;
      a[byte] = static_cast<std::uint8_t>((on ? (cur | mask) : (cur & ~mask)) & 0xffu);
    }
  }

  void build_csd(std::size_t) noexcept {
    csd_ = {};
    put_bits(csd_, 127, 126, 3);    // CSD_STRUCTURE: defined by EXT_CSD
    put_bits(csd_, 125, 122, 4);    // SPEC_VERS: 4.x
    put_bits(csd_, 119, 112, 0x27); // TAAC
    put_bits(csd_, 111, 104, 1);    // NSAC
    put_bits(csd_, 103, 96, 0x32);  // TRAN_SPEED: 26 MHz
    put_bits(csd_, 95, 84, 0x8f5);  // CCC
    put_bits(csd_, 83, 80, 9);      // READ_BL_LEN: 512
    put_bits(csd_, 73, 62, 0xfff);  // C_SIZE: capacity is in EXT_CSD.SEC_COUNT
    put_bits(csd_, 25, 22, 9);      // WRITE_BL_LEN: 512
  }

  void build_ext_csd(std::size_t user_blocks, std::size_t boot_blocks) noexcept {
    ext_ = {};
    const auto sc = static_cast<std::uint32_t>(user_blocks & 0xffff'ffffu);
    for (std::size_t i = 0; i < 4; ++i)
      ext_[emmc_ext_csd_sec_count + i] = static_cast<std::uint8_t>((sc >> (8 * i)) & 0xffu);
    ext_[emmc_ext_csd_rev] = 8; // v5.1
    ext_[196] = 0x07;           // DEVICE_TYPE
    const std::size_t rmult = rpmb_.size_bytes() / (128 * 1024);
    ext_[mmc_ext_csd_rpmb_size_mult] = static_cast<std::uint8_t>((rmult > 128 ? 128 : rmult) & 0xffu);
    const std::size_t bmult = (boot_blocks * emmc_block_size) / (128 * 1024);
    ext_[emmc_ext_csd_boot_size_mult] = static_cast<std::uint8_t>((bmult > 255 ? 255 : bmult) & 0xffu);
    const std::size_t mb = rpmb_.max_blocks();
    ext_[mmc_ext_csd_rel_wr_sec_c] = static_cast<std::uint8_t>((mb > 255 ? 255 : mb) & 0xffu);
  }

  void reset_state() noexcept {
    state_ = emmc_state::idle;
    rca_ = 1;
    sticky_ = 0;
    count_valid_ = false;
    reply_valid_ = false;
    erase_start_valid_ = false;
    erase_end_valid_ = false;
    ext_[179] = static_cast<std::uint8_t>(ext_[179] & ~7u); // partition access is volatile
    ext_[emmc_ext_csd_bus_width] = 0;
    ext_[emmc_ext_csd_hs_timing] = 0;
  }

  // Over the state alone: the identity it replies with is another field of the chip.
  [[nodiscard]] static std::uint32_t advance(emmc_state &state, emmc_state next, std::uint32_t err, mmc_reply &rep,
                                             const id_t &id) noexcept {
    state = next;
    fill_long(rep, id);
    return err;
  }

  static void fill_long(mmc_reply &rep, const id_t &id) noexcept {
    for (std::size_t w = 0; w < 4; ++w)
      rep.long_resp[w] = (std::uint32_t{id[4 * w]} << 24) | (std::uint32_t{id[4 * w + 1]} << 16) |
                         (std::uint32_t{id[4 * w + 2]} << 8) | std::uint32_t{id[4 * w + 3]};
  }

  [[nodiscard]] std::uint32_t do_op_cond(mmc_reply &rep) noexcept {
    if (state_ != emmc_state::idle && state_ != emmc_state::ready)
      return mmc_status::illegal_command;
    state_ = emmc_state::ready;
    rep.ocr = ocr_value;
    return 0;
  }

  [[nodiscard]] std::uint32_t do_set_rca(std::uint32_t arg) noexcept {
    if (state_ != emmc_state::ident && state_ != emmc_state::stby)
      return mmc_status::illegal_command;
    const std::uint32_t rca = arg >> 16;
    if (rca == 0)
      return mmc_status::illegal_command;
    rca_ = rca;
    state_ = emmc_state::stby;
    return 0;
  }

  [[nodiscard]] std::uint32_t do_select(std::uint32_t arg) noexcept {
    if (state_ != emmc_state::stby && state_ != emmc_state::tran)
      return mmc_status::illegal_command;
    state_ = (arg >> 16) == rca_ ? emmc_state::tran : emmc_state::stby;
    return 0;
  }

  [[nodiscard]] std::uint32_t do_id_read(std::uint32_t arg, const id_t &id, mmc_reply &rep) const noexcept {
    if (state_ != emmc_state::stby || (arg >> 16) != rca_)
      return mmc_status::illegal_command;
    fill_long(rep, id);
    return 0;
  }

  [[nodiscard]] std::uint32_t do_status(std::uint32_t arg, mmc_reply &rep) noexcept {
    if ((state_ != emmc_state::stby && state_ != emmc_state::tran) || (arg >> 16) != rca_) {
      sticky_ |= mmc_status::illegal_command;
      rep.r1 = status_for(state_) | mmc_status::illegal_command;
      return mmc_status::illegal_command;
    }
    rep.r1 = status_for(state_) | sticky_;
    sticky_ = 0;
    return 0;
  }

  [[nodiscard]] std::uint32_t do_switch(std::uint32_t arg) noexcept {
    const std::uint32_t access = (arg >> 24) & 3u;
    const std::uint32_t index = (arg >> 16) & 0xffu;
    const std::uint32_t value = (arg >> 8) & 0xffu;
    if (access == 0)
      return 0; // command-set switch: nothing to do
    if (index != 179 && index != emmc_ext_csd_bus_width && index != emmc_ext_csd_hs_timing)
      return mmc_status::switch_error; // read-only (or unmodelled) EXT_CSD byte
    const std::uint32_t cur = ext_[index];
    const std::uint32_t next = access == 1 ? (cur | value) : (access == 2 ? (cur & ~value) : value);
    if (index == 179) {
      const std::uint32_t part = next & 7u;
      if ((part == 1 || part == 2) && boot_[0].size() == 0)
        return mmc_status::switch_error;
      if (part > mmc_partition_rpmb)
        return mmc_status::switch_error;
      count_valid_ = false;
      reply_valid_ = false;
    }
    ext_[index] = static_cast<std::uint8_t>(next & 0xffu);
    return 0;
  }

  [[nodiscard]] std::uint32_t do_ext_csd(reloco::span<std::uint8_t> out, mmc_reply &rep) const noexcept {
    if (out.size() < emmc_block_size)
      return mmc_status::block_len_error;
    for (std::size_t i = 0; i < emmc_block_size; ++i)
      out[i] = ext_[i];
    rep.blocks = 1;
    return 0;
  }

  [[nodiscard]] std::uint32_t do_set_count(std::uint32_t arg) noexcept {
    const std::uint32_t n = arg & 0xffffu;
    if (n == 0)
      return mmc_status::block_len_error;
    block_count_ = n;
    reliable_ = (arg & mmc_reliable_write) != 0;
    count_valid_ = true;
    return 0;
  }

  /** Data area of the currently selected non-RPMB partition. */
  [[nodiscard]] reloco::span<std::uint8_t> area() & noexcept RELOCO_LIFETIMEBOUND {
    const std::uint32_t p = partition();
    return p == 0 ? user_ : boot_[p - 1];
  }
  [[nodiscard]] reloco::span<std::uint8_t> area() && = delete;

  /** Block count for a data command; 0 means a block-count error (and consumes CMD23). */
  [[nodiscard]] std::size_t take_count(bool multi, std::size_t span_bytes) noexcept {
    if (!multi)
      return 1;
    const bool had = count_valid_;
    count_valid_ = false;
    return had ? block_count_ : span_bytes / emmc_block_size;
  }

  [[nodiscard]] reloco::result<std::uint32_t> do_read(const mmc_command &cmd, reloco::span<std::uint8_t> out,
                                                      mmc_reply &rep) noexcept {
    const bool multi = cmd.index == mmc_cmd::read_multiple;
    if (rpmb_selected()) {
      if (!multi || !count_valid_)
        return std::uint32_t{mmc_status::illegal_command};
      const std::size_t n = block_count_;
      count_valid_ = false;
      if (!reply_valid_)
        return std::uint32_t{mmc_status::card_error};
      if (n != reply_count_ || out.size() < n * emmc_block_size)
        return std::uint32_t{mmc_status::block_len_error};
      for (std::size_t b = 0; b < n; ++b)
        for (std::size_t i = 0; i < emmc_block_size; ++i)
          out[b * emmc_block_size + i] = reply_[b].bytes[i];
      reply_valid_ = false;
      rep.blocks = n;
      return std::uint32_t{0};
    }
    const std::size_t n = take_count(multi, out.size());
    if (n == 0 || out.size() < n * emmc_block_size)
      return std::uint32_t{mmc_status::block_len_error};
    const auto a = area();
    const std::size_t total = a.size() / emmc_block_size;
    if (cmd.arg >= total || n > total - cmd.arg)
      return std::uint32_t{mmc_status::address_out_of_range};
    const std::size_t base = std::size_t{cmd.arg} * emmc_block_size;
    for (std::size_t i = 0; i < n * emmc_block_size; ++i)
      out[i] = a[base + i];
    rep.blocks = n;
    return std::uint32_t{0};
  }

  [[nodiscard]] reloco::result<std::uint32_t> do_write(const mmc_command &cmd, reloco::span<const std::uint8_t> in,
                                                       mmc_reply &rep) noexcept {
    const bool multi = cmd.index == mmc_cmd::write_multiple;
    if (rpmb_selected()) {
      if (!multi || !count_valid_)
        return std::uint32_t{mmc_status::illegal_command};
      const std::size_t n = block_count_;
      const bool reliable = reliable_;
      count_valid_ = false;
      if (!reliable)
        return std::uint32_t{mmc_status::card_error};
      if (n > req_.size() || in.size() < n * emmc_block_size)
        return std::uint32_t{mmc_status::block_len_error};
      for (std::size_t b = 0; b < n; ++b)
        for (std::size_t i = 0; i < emmc_block_size; ++i)
          req_[b].bytes[i] = in[b * emmc_block_size + i];
      reply_valid_ = false;
      auto got = rpmb_.transact(reloco::span<const rpmb_frame>(req_).subspan(0, n), reply_);
      rep.blocks = n;
      if (!got) {
        if (got.error() == reloco::error::io_error)
          return reloco::unexpected(got.error());
        return std::uint32_t{mmc_status::card_error};
      }
      reply_count_ = *got;
      reply_valid_ = reply_count_ != 0;
      return std::uint32_t{0};
    }
    const std::size_t n = take_count(multi, in.size());
    if (n == 0 || in.size() < n * emmc_block_size)
      return std::uint32_t{mmc_status::block_len_error};
    const auto a = area();
    const std::size_t total = a.size() / emmc_block_size;
    if (cmd.arg >= total || n > total - cmd.arg)
      return std::uint32_t{mmc_status::address_out_of_range};
    const std::size_t base = std::size_t{cmd.arg} * emmc_block_size;
    for (std::size_t i = 0; i < n * emmc_block_size; ++i)
      a[base + i] = in[i];
    rep.blocks = n;
    return std::uint32_t{0};
  }

  [[nodiscard]] std::uint32_t do_erase(const mmc_command &cmd) noexcept {
    if (rpmb_selected())
      return mmc_status::illegal_command;
    if (cmd.index == mmc_cmd::erase_group_start) {
      erase_start_ = cmd.arg;
      erase_start_valid_ = true;
      return 0;
    }
    if (cmd.index == mmc_cmd::erase_group_end) {
      if (!erase_start_valid_)
        return mmc_status::erase_seq_error;
      erase_end_ = cmd.arg;
      erase_end_valid_ = true;
      return 0;
    }
    const bool seq = erase_start_valid_ && erase_end_valid_;
    erase_start_valid_ = false;
    erase_end_valid_ = false;
    if (!seq)
      return mmc_status::erase_seq_error;
    const std::uint32_t first = erase_start_;
    const std::uint32_t last = erase_end_;
    if (first > last)
      return mmc_status::erase_param;
    const auto a = area();
    const std::size_t total = a.size() / emmc_block_size;
    if (last >= total)
      return mmc_status::address_out_of_range;
    const std::size_t from = std::size_t{first} * emmc_block_size;
    const std::size_t to = (std::size_t{last} + 1) * emmc_block_size;
    a.subspan(from, to - from).fill(0); // ERASED_MEM_CONT = 0
    return 0;
  }

  rpmb rpmb_;
  reloco::span<std::uint8_t> user_;
  reloco::array<reloco::span<std::uint8_t>, 2> boot_{};
  reloco::span<rpmb_frame> req_;
  reloco::span<rpmb_frame> reply_;
  id_t cid_{};
  id_t csd_{};
  reloco::array<std::uint8_t, emmc_block_size> ext_{};
  std::size_t reply_count_ = 0;
  std::size_t block_count_ = 0;
  std::uint32_t rca_ = 1;
  std::uint32_t sticky_ = 0;
  std::uint32_t erase_start_ = 0;
  std::uint32_t erase_end_ = 0;
  emmc_state state_ = emmc_state::idle;
  bool configured_ = false;
  bool reliable_ = false;
  bool count_valid_ = false;
  bool reply_valid_ = false;
  bool erase_start_valid_ = false;
  bool erase_end_valid_ = false;
};

} // namespace structo::sim
