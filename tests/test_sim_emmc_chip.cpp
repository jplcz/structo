// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "test_cell.hpp"
#include <gtest/gtest.h>
#include <mbedtls/md.h>
#include <structo/sim/rpmb/emmc_chip.hpp>

#include <vector>

using namespace structo::sim;

namespace {

using bytes = std::vector<std::uint8_t>;

mmc_reply ok(reloco::result<mmc_reply> r) {
  EXPECT_TRUE(r);
  return r ? *r : mmc_reply{};
}

struct chip_fixture : ::testing::Test {
  const test_cell<bytes> user{bytes(64 * 512)};
  const test_cell<bytes> boot_a{bytes(8 * 512)};
  const test_cell<bytes> boot_b{bytes(8 * 512)};
  const test_cell<bytes> rpmb_mem{bytes(16 * 1024)};
  const test_cell<std::vector<rpmb_frame>> req{std::vector<rpmb_frame>(4)};
  const test_cell<std::vector<rpmb_frame>> resp{std::vector<rpmb_frame>(4)};
  const test_cell<emmc_chip> chip{};

  emmc_chip_config config() const {
    emmc_chip_config c;
    c.user = *user;
    c.boot = {reloco::span<std::uint8_t>(*boot_a), reloco::span<std::uint8_t>(*boot_b)};
    c.rpmb_storage = *rpmb_mem;
    c.rpmb_request = *req;
    c.rpmb_reply = *resp;
    c.rpmb_max_blocks = 4;
    return c;
  }

  mmc_reply cmd(mmc_cmd c, std::uint32_t arg, reloco::span<const std::uint8_t> in = {},
                reloco::span<std::uint8_t> out = {}) const {
    return ok(chip->try_command(mmc_command{c, arg}, in, out));
  }
  std::uint32_t err(mmc_cmd c, std::uint32_t arg, reloco::span<const std::uint8_t> in = {},
                    reloco::span<std::uint8_t> out = {}) const {
    return cmd(c, arg, in, out).r1 & mmc_status::error_mask;
  }

  void enumerate() const {
    ASSERT_EQ(err(mmc_cmd::go_idle_state, 0), 0u);
    ASSERT_EQ(cmd(mmc_cmd::send_op_cond, 0x40ff8080u).ocr & 0x80000000u, 0x80000000u);
    ASSERT_EQ(err(mmc_cmd::all_send_cid, 0), 0u);
    ASSERT_EQ(err(mmc_cmd::set_relative_addr, 2u << 16), 0u);
    ASSERT_EQ(err(mmc_cmd::select_card, 2u << 16), 0u);
    ASSERT_EQ(chip->state(), emmc_state::tran);
  }
  void select_partition(std::uint32_t p) const { EXPECT_EQ(err(mmc_cmd::switch_, mmc_switch_arg(179, p)), 0u); }
};

TEST_F(chip_fixture, InitValidation) {
  EXPECT_EQ(chip->try_command(mmc_command{}, {}, {}).error(), reloco::error::not_initialized);
  auto c = config();
  c.user = {};
  EXPECT_FALSE(chip->try_init(c));
  c = config();
  c.boot = {reloco::span<std::uint8_t>(*boot_a), reloco::span<std::uint8_t>{}};
  EXPECT_FALSE(chip->try_init(c));
  c = config();
  const reloco::span<rpmb_frame> all(*req);
  c.rpmb_request = all.subspan(0, 2);
  EXPECT_FALSE(chip->try_init(c));
  EXPECT_TRUE(chip->try_init(config()));
  EXPECT_EQ(chip->user_blocks(), 64u);
  EXPECT_EQ(chip->state(), emmc_state::idle);
}

TEST_F(chip_fixture, Enumeration) {
  ASSERT_TRUE(chip->try_init(config()));
  // Commands out of order are illegal.
  EXPECT_EQ(err(mmc_cmd::all_send_cid, 0), mmc_status::illegal_command);
  EXPECT_EQ(err(mmc_cmd::select_card, 1u << 16), mmc_status::illegal_command);
  EXPECT_EQ(err(mmc_cmd::read_single, 0), mmc_status::illegal_command);
  ASSERT_EQ(err(mmc_cmd::go_idle_state, 0), 0u);
  EXPECT_EQ(cmd(mmc_cmd::send_op_cond, 0).ocr, 0xc0ff8080u);
  EXPECT_EQ(chip->state(), emmc_state::ready);
  const auto cid = cmd(mmc_cmd::all_send_cid, 0);
  EXPECT_EQ(cid.long_resp[0] >> 24, 0x15u);
  EXPECT_EQ(chip->state(), emmc_state::ident);
  EXPECT_EQ(err(mmc_cmd::set_relative_addr, 0), mmc_status::illegal_command);
  EXPECT_EQ(err(mmc_cmd::set_relative_addr, 5u << 16), 0u);
  EXPECT_EQ(chip->state(), emmc_state::stby);
  EXPECT_EQ(chip->rca(), 5u);
  // CSD/CID readable in stand-by with the right RCA only.
  EXPECT_EQ(err(mmc_cmd::send_csd, 4u << 16), mmc_status::illegal_command);
  const auto csd = cmd(mmc_cmd::send_csd, 5u << 16);
  EXPECT_EQ(csd.long_resp[0] >> 30, 3u); // CSD_STRUCTURE
  const auto cid2 = cmd(mmc_cmd::send_cid, 5u << 16);
  EXPECT_EQ(cid2.long_resp[0], cid.long_resp[0]);
  // Deselect by selecting another RCA.
  EXPECT_EQ(err(mmc_cmd::select_card, 5u << 16), 0u);
  EXPECT_EQ(chip->state(), emmc_state::tran);
  EXPECT_EQ(err(mmc_cmd::select_card, 9u << 16), 0u);
  EXPECT_EQ(chip->state(), emmc_state::stby);
}

TEST_F(chip_fixture, ExtCsdAndStatus) {
  ASSERT_TRUE(chip->try_init(config()));
  enumerate();
  bytes ext(512);
  const auto r = cmd(mmc_cmd::send_ext_csd, 0, {}, ext);
  EXPECT_EQ(r.blocks, 1u);
  EXPECT_EQ(ext.at(emmc_ext_csd_sec_count), 64u);
  EXPECT_EQ(ext.at(mmc_ext_csd_rpmb_size_mult), 0u); // 16 KiB < 128 KiB unit
  EXPECT_EQ(ext.at(emmc_ext_csd_rev), 8u);
  EXPECT_EQ(r.r1 & 0x1e00u, mmc_status::state_tran);
  EXPECT_EQ(err(mmc_cmd::send_ext_csd, 0, {}, reloco::span<std::uint8_t>(ext).subspan(0, 100)),
            mmc_status::block_len_error);
  // The error is sticky until CMD13 reads it.
  EXPECT_EQ(cmd(mmc_cmd::send_status, 2u << 16).r1 & mmc_status::block_len_error, mmc_status::block_len_error);
  EXPECT_EQ(cmd(mmc_cmd::send_status, 2u << 16).r1 & mmc_status::error_mask, 0u);
  EXPECT_EQ(err(mmc_cmd::send_status, 7u << 16), mmc_status::illegal_command);
}

TEST_F(chip_fixture, UserReadWrite) {
  ASSERT_TRUE(chip->try_init(config()));
  enumerate();
  EXPECT_EQ(err(mmc_cmd::set_blocklen, 512), 0u);
  EXPECT_EQ(err(mmc_cmd::set_blocklen, 256), mmc_status::block_len_error);
  bytes w(512);
  for (std::size_t i = 0; i < w.size(); ++i)
    w.at(i) = static_cast<std::uint8_t>(i & 0xffu);
  EXPECT_EQ(err(mmc_cmd::write_block, 10, w), 0u);
  bytes r(512);
  EXPECT_EQ(cmd(mmc_cmd::read_single, 10, {}, r).blocks, 1u);
  EXPECT_EQ(r, w);

  // CMD23-bounded multi-block write.
  bytes w3(3 * 512, 0xa5);
  EXPECT_EQ(err(mmc_cmd::set_block_count, 3), 0u);
  EXPECT_EQ(cmd(mmc_cmd::write_multiple, 20, w3).blocks, 3u);
  bytes r3(3 * 512);
  EXPECT_EQ(err(mmc_cmd::set_block_count, 3), 0u);
  EXPECT_EQ(cmd(mmc_cmd::read_multiple, 20, {}, r3).blocks, 3u);
  EXPECT_EQ(r3, w3);

  // Open-ended: length from the span.
  bytes w2(2 * 512, 0x11);
  EXPECT_EQ(cmd(mmc_cmd::write_multiple, 30, w2).blocks, 2u);
  EXPECT_EQ(err(mmc_cmd::stop_transmission, 0), 0u);
  EXPECT_EQ(user->at(30 * 512), 0x11u);
  EXPECT_EQ(user->at(31 * 512 + 511), 0x11u);

  // Range and short-buffer errors.
  EXPECT_EQ(err(mmc_cmd::read_single, 64, {}, r), mmc_status::address_out_of_range);
  EXPECT_EQ(err(mmc_cmd::set_block_count, 3), 0u);
  EXPECT_EQ(err(mmc_cmd::write_multiple, 62, w3), mmc_status::address_out_of_range);
  EXPECT_EQ(err(mmc_cmd::write_block, 1, reloco::span<const std::uint8_t>(w).subspan(0, 10)),
            mmc_status::block_len_error);
}

TEST_F(chip_fixture, BootPartitions) {
  ASSERT_TRUE(chip->try_init(config()));
  enumerate();
  bytes w(512, 0x77);
  select_partition(1);
  EXPECT_EQ(chip->partition(), 1u);
  EXPECT_EQ(err(mmc_cmd::write_block, 2, w), 0u);
  EXPECT_EQ(boot_a->at(2 * 512), 0x77u);
  EXPECT_EQ(user->at(2 * 512), 0u);
  EXPECT_EQ(err(mmc_cmd::write_block, 8, w), mmc_status::address_out_of_range);
  select_partition(2);
  bytes r(512);
  EXPECT_EQ(err(mmc_cmd::read_single, 2, {}, r), 0u);
  EXPECT_EQ(r.at(0), 0u); // boot2 is separate
  select_partition(0);
  EXPECT_EQ(err(mmc_cmd::read_single, 2, {}, r), 0u);
  EXPECT_EQ(r.at(0), 0u);
  EXPECT_EQ(err(mmc_cmd::switch_, mmc_switch_arg(179, 5)), mmc_status::switch_error);
  EXPECT_EQ(err(mmc_cmd::switch_, mmc_switch_arg(212, 5)), mmc_status::switch_error);
  // Bus width / timing are accepted.
  EXPECT_EQ(err(mmc_cmd::switch_, mmc_switch_arg(183, 2)), 0u);
  EXPECT_EQ(chip->bus_width(), 2u);
}

TEST_F(chip_fixture, NoBootPartitions) {
  auto c = config();
  c.boot = {};
  ASSERT_TRUE(chip->try_init(c));
  enumerate();
  EXPECT_EQ(err(mmc_cmd::switch_, mmc_switch_arg(179, 1)), mmc_status::switch_error);
}

TEST_F(chip_fixture, Erase) {
  ASSERT_TRUE(chip->try_init(config()));
  enumerate();
  bytes w(512, 0xee);
  for (std::uint32_t b = 4; b < 8; ++b)
    EXPECT_EQ(err(mmc_cmd::write_block, b, w), 0u);
  EXPECT_EQ(err(mmc_cmd::erase, 0), mmc_status::erase_seq_error);
  EXPECT_EQ(err(mmc_cmd::erase_group_end, 5), mmc_status::erase_seq_error);
  EXPECT_EQ(err(mmc_cmd::erase_group_start, 5), 0u);
  EXPECT_EQ(err(mmc_cmd::erase_group_end, 6), 0u);
  EXPECT_EQ(err(mmc_cmd::erase, 0), 0u);
  EXPECT_EQ(user->at(4 * 512), 0xeeu);
  EXPECT_EQ(user->at(5 * 512), 0u);
  EXPECT_EQ(user->at(6 * 512 + 511), 0u);
  EXPECT_EQ(user->at(7 * 512), 0xeeu);
  EXPECT_EQ(err(mmc_cmd::erase_group_start, 9), 0u);
  EXPECT_EQ(err(mmc_cmd::erase_group_end, 8), 0u);
  EXPECT_EQ(err(mmc_cmd::erase, 0), mmc_status::erase_param);
  EXPECT_EQ(err(mmc_cmd::erase_group_start, 60), 0u);
  EXPECT_EQ(err(mmc_cmd::erase_group_end, 64), 0u);
  EXPECT_EQ(err(mmc_cmd::erase, 0), mmc_status::address_out_of_range);
  select_partition(3);
  EXPECT_EQ(err(mmc_cmd::erase_group_start, 0), mmc_status::illegal_command);
}

TEST_F(chip_fixture, ResetClearsVolatileState) {
  ASSERT_TRUE(chip->try_init(config()));
  enumerate();
  select_partition(1);
  EXPECT_EQ(err(mmc_cmd::switch_, mmc_switch_arg(183, 1)), 0u);
  EXPECT_EQ(err(mmc_cmd::go_idle_state, 0), 0u);
  EXPECT_EQ(chip->state(), emmc_state::idle);
  EXPECT_EQ(chip->partition(), 0u);
  EXPECT_EQ(chip->bus_width(), 0u);
}

TEST_F(chip_fixture, RpmbThroughChip) {
  ASSERT_TRUE(chip->try_init(config()));
  bytes key(32, 0x42);
  ASSERT_TRUE(chip->rpmb_core().try_set_key(key));
  enumerate();
  select_partition(3);

  // Single-block access to RPMB is illegal; CMD25 needs CMD23 with the reliable-write bit.
  bytes blk(512);
  EXPECT_EQ(err(mmc_cmd::write_block, 0, blk), mmc_status::illegal_command);
  EXPECT_EQ(err(mmc_cmd::write_multiple, 0, blk), mmc_status::illegal_command);
  EXPECT_EQ(err(mmc_cmd::set_block_count, 1), 0u);
  EXPECT_EQ(err(mmc_cmd::write_multiple, 0, blk), mmc_status::card_error);

  // Read-counter request: request type 0x0002 at offset 510, nonce at 484.
  rpmb_frame q;
  q.set_req_resp(rpmb_req::read_counter);
  for (std::size_t i = 0; i < 16; ++i)
    q.bytes[484 + i] = static_cast<std::uint8_t>(i + 1);
  EXPECT_EQ(err(mmc_cmd::set_block_count, 1u | mmc_reliable_write), 0u);
  EXPECT_EQ(err(mmc_cmd::write_multiple, 0, q.bytes), 0u);
  bytes out(512);
  EXPECT_EQ(err(mmc_cmd::set_block_count, 1), 0u);
  EXPECT_EQ(cmd(mmc_cmd::read_multiple, 0, {}, out).blocks, 1u);
  EXPECT_EQ(out.at(510), 0x02u);
  EXPECT_EQ(out.at(511), 0u);
  EXPECT_EQ(out.at(484), 1u); // nonce echoed
  // No response pending any more.
  EXPECT_EQ(err(mmc_cmd::set_block_count, 1), 0u);
  EXPECT_EQ(err(mmc_cmd::read_multiple, 0, {}, out), mmc_status::card_error);
  // Erase is refused on RPMB; switching back exposes the user area again.
  select_partition(0);
  EXPECT_EQ(err(mmc_cmd::read_single, 0, {}, out), 0u);
}

} // namespace
