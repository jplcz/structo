// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>
#include <mbedtls/md.h>
#include <reloco/array.hpp>
#include <structo/sim/rpmb/mmc_rpmb.hpp>

#include <vector>

using namespace structo::sim;

namespace {

using bytes = std::vector<std::uint8_t>;

bytes hmac(const bytes &key, const rpmb_frame &f) {
  RELOCO_UNSAFE("the lengths are those of the key and the data; out holds the 32 bytes of a SHA-256 MAC") {
    bytes out(32);
    auto h = f.hashed();
    EXPECT_EQ(mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key.data(), key.size(), h.data(), h.size(),
                              out.data()),
              0);
    return out;
  }
}

struct mmc_fixture : ::testing::Test {
  bytes backing = bytes(16 * 1024);
  rpmb core;
  bytes key = bytes(32, 0x42);
  std::vector<rpmb_frame> reply = std::vector<rpmb_frame>(4);
  mmc_rpmb card{core, reply};

  void SetUp() override { ASSERT_TRUE(core.try_init(backing, rpmb_config{4})); }

  std::uint32_t cmd(mmc_cmd c, std::uint32_t arg, reloco::span<const rpmb_frame> in = {},
                    reloco::span<rpmb_frame> out = {}) {
    auto r = card.try_command(mmc_command{c, arg}, in, out);
    EXPECT_TRUE(r);
    return r ? r->r1 : 0;
  }
  void select_rpmb() { EXPECT_EQ(cmd(mmc_cmd::switch_, mmc_switch_arg(179, 3)) & mmc_status::error_mask, 0u); }

  // The canonical host sequence: CMD23(reliable) + CMD25, then (optionally) CMD23 + CMD18.
  std::uint32_t send(const rpmb_frame &req) {
    EXPECT_EQ(cmd(mmc_cmd::set_block_count, 1u | mmc_reliable_write), mmc_status::ready_for_data | mmc_status::state_tran);
    return cmd(mmc_cmd::write_multiple, 0, reloco::span<const rpmb_frame>(&req, 1));
  }
  rpmb_frame fetch() {
    rpmb_frame resp;
    EXPECT_EQ(cmd(mmc_cmd::set_block_count, 1) & mmc_status::error_mask, 0u);
    EXPECT_EQ(cmd(mmc_cmd::read_multiple, 0, {}, reloco::span<rpmb_frame>(&resp, 1)) & mmc_status::error_mask, 0u);
    return resp;
  }
  void program_key() {
    rpmb_frame q;
    q.set_req_resp(rpmb_req::program_key);
    q.set_key_mac(key);
    EXPECT_EQ(send(q) & mmc_status::error_mask, 0u);
    rpmb_frame rq;
    rq.set_req_resp(rpmb_req::read_result);
    EXPECT_EQ(send(rq) & mmc_status::error_mask, 0u);
    EXPECT_EQ(fetch().result(), 0u);
  }
};

} // namespace

TEST_F(mmc_fixture, RpmbCommandsNeedPartitionSwitch) {
  EXPECT_NE(cmd(mmc_cmd::set_block_count, 1) & mmc_status::illegal_command, 0u);
  select_rpmb();
  EXPECT_EQ(card.partition(), 3u);
  EXPECT_EQ(cmd(mmc_cmd::set_block_count, 1) & mmc_status::illegal_command, 0u);
  EXPECT_EQ(cmd(mmc_cmd::switch_, mmc_switch_arg(179, 0)) & mmc_status::error_mask, 0u);
  EXPECT_EQ(card.partition(), 0u);
}

TEST_F(mmc_fixture, SwitchRejectsOtherPartitions) {
  EXPECT_NE(cmd(mmc_cmd::switch_, mmc_switch_arg(179, 1)) & mmc_status::switch_error, 0u);
  EXPECT_EQ(card.partition(), 0u);
}

TEST_F(mmc_fixture, ExtCsdReportsRpmbSize) {
  rpmb_frame ext;
  EXPECT_EQ(cmd(mmc_cmd::send_ext_csd, 0, {}, reloco::span<rpmb_frame>(&ext, 1)) & mmc_status::error_mask, 0u);
  EXPECT_EQ(ext.bytes[mmc_ext_csd_rpmb_size_mult], 1);
  select_rpmb();
  EXPECT_EQ(cmd(mmc_cmd::send_ext_csd, 0, {}, reloco::span<rpmb_frame>(&ext, 1)) & mmc_status::error_mask, 0u);
  EXPECT_EQ(ext.bytes[mmc_ext_csd_partition_config], 3);
}

TEST_F(mmc_fixture, WriteWithoutCmd23Fails) {
  select_rpmb();
  rpmb_frame q;
  q.set_req_resp(rpmb_req::read_counter);
  EXPECT_NE(cmd(mmc_cmd::write_multiple, 0, reloco::span<const rpmb_frame>(&q, 1)) & mmc_status::illegal_command, 0u);
}

TEST_F(mmc_fixture, WriteNeedsReliableBit) {
  select_rpmb();
  rpmb_frame q;
  q.set_req_resp(rpmb_req::read_counter);
  EXPECT_EQ(cmd(mmc_cmd::set_block_count, 1) & mmc_status::error_mask, 0u);
  EXPECT_NE(cmd(mmc_cmd::write_multiple, 0, reloco::span<const rpmb_frame>(&q, 1)) & mmc_status::card_error, 0u);
}

TEST_F(mmc_fixture, Cmd23AppliesToOneCommandOnly) {
  select_rpmb();
  rpmb_frame q;
  q.set_req_resp(rpmb_req::read_counter);
  (void)send(q);
  EXPECT_NE(cmd(mmc_cmd::write_multiple, 0, reloco::span<const rpmb_frame>(&q, 1)) & mmc_status::illegal_command, 0u);
}

TEST_F(mmc_fixture, ProgramKeyAndReadCounter) {
  select_rpmb();
  program_key();
  rpmb_frame q;
  q.set_req_resp(rpmb_req::read_counter);
  bytes nonce(16, 9);
  q.set_nonce(nonce);
  EXPECT_EQ(send(q) & mmc_status::error_mask, 0u);
  auto r = fetch();
  EXPECT_EQ(r.req_resp(), 0x0200u);
  EXPECT_EQ(r.write_counter(), 0u);
  const auto mac = r.key_mac();
  const bytes expect = hmac(key, r);
  for (std::size_t i = 0; i < 32; ++i)
    EXPECT_EQ(mac[i], expect.at(i));
}

TEST_F(mmc_fixture, WriteReadThroughCommands) {
  select_rpmb();
  program_key();
  rpmb_frame w;
  w.set_req_resp(rpmb_req::write_data);
  w.set_address(3);
  w.set_block_count(1);
  w.set_write_counter(0);
  bytes d(256, 0x77);
  w.set_data(d);
  const bytes m = hmac(key, w);
  w.set_key_mac(m);
  EXPECT_EQ(send(w) & mmc_status::error_mask, 0u);
  rpmb_frame rq;
  rq.set_req_resp(rpmb_req::read_result);
  EXPECT_EQ(send(rq) & mmc_status::error_mask, 0u);
  auto res = fetch();
  EXPECT_EQ(res.result(), 0u);
  EXPECT_EQ(res.write_counter(), 1u);

  rpmb_frame rd;
  rd.set_req_resp(rpmb_req::read_data);
  rd.set_address(3);
  rd.set_block_count(1);
  EXPECT_EQ(send(rd) & mmc_status::error_mask, 0u);
  auto got = fetch();
  const auto gd = got.data();
  EXPECT_EQ(gd[0], 0x77);
}

TEST_F(mmc_fixture, ReadWithoutRequestFails) {
  select_rpmb();
  rpmb_frame resp;
  EXPECT_EQ(cmd(mmc_cmd::set_block_count, 1) & mmc_status::error_mask, 0u);
  EXPECT_NE(cmd(mmc_cmd::read_multiple, 0, {}, reloco::span<rpmb_frame>(&resp, 1)) & mmc_status::card_error, 0u);
}

TEST_F(mmc_fixture, ReadBlockCountMismatch) {
  select_rpmb();
  program_key();
  rpmb_frame q;
  q.set_req_resp(rpmb_req::read_counter);
  (void)send(q);
  reloco::array<rpmb_frame, 2> two;
  EXPECT_EQ(cmd(mmc_cmd::set_block_count, 2) & mmc_status::error_mask, 0u);
  EXPECT_NE(cmd(mmc_cmd::read_multiple, 0, {}, reloco::span<rpmb_frame>(two)) & mmc_status::block_len_error, 0u);
}

TEST_F(mmc_fixture, SendStatusReturnsAndClearsSticky) {
  (void)cmd(mmc_cmd::set_block_count, 1); // illegal: not in RPMB
  EXPECT_NE(cmd(mmc_cmd::send_status, 0) & mmc_status::illegal_command, 0u);
  EXPECT_EQ(cmd(mmc_cmd::send_status, 0) & mmc_status::error_mask, 0u);
}

TEST_F(mmc_fixture, StopTransmissionDropsBlockCount) {
  select_rpmb();
  EXPECT_EQ(cmd(mmc_cmd::set_block_count, 1 | mmc_reliable_write) & mmc_status::error_mask, 0u);
  (void)cmd(mmc_cmd::stop_transmission, 0);
  rpmb_frame q;
  EXPECT_NE(cmd(mmc_cmd::write_multiple, 0, reloco::span<const rpmb_frame>(&q, 1)) & mmc_status::illegal_command, 0u);
}

TEST_F(mmc_fixture, UninitialisedCoreIsError) {
  rpmb empty;
  std::vector<rpmb_frame> buf(1);
  mmc_rpmb c(empty, buf);
  EXPECT_FALSE(c.try_command(mmc_command{mmc_cmd::send_status, 0}, {}, {}));
}
