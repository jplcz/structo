// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "test_cell.hpp"
#include <gtest/gtest.h>
#include <mbedtls/md.h>
#include <reloco/array.hpp>
#include <structo/sim/rpmb/rpmb.hpp>

#include <vector>

using namespace structo::sim;

namespace {

using bytes = std::vector<std::uint8_t>;

bytes make_key() {
  bytes k(32);
  for (std::size_t i = 0; i < k.size(); ++i)
    k.at(i) = static_cast<std::uint8_t>(0xa0 + i);
  return k;
}

// Independent HMAC-SHA256 over the hashed part of the frames (mbedTLS used directly, not via the model).
std::vector<std::uint8_t> hmac(const bytes &key, const std::vector<rpmb_frame> &frames) {
  RELOCO_UNSAFE("the context is set up here, and each length is the size of its buffer") {
    mbedtls_md_context_t c;
    mbedtls_md_init(&c);
    EXPECT_EQ(mbedtls_md_setup(&c, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1), 0);
    EXPECT_EQ(mbedtls_md_hmac_starts(&c, key.data(), key.size()), 0);
    for (const auto &f : frames) {
      auto h = f.hashed();
      EXPECT_EQ(mbedtls_md_hmac_update(&c, h.data(), h.size()), 0);
    }
    bytes out(32);
    EXPECT_EQ(mbedtls_md_hmac_finish(&c, out.data()), 0);
    mbedtls_md_free(&c);
    return out;
  }
}

struct rpmb_fixture : ::testing::Test {
  const test_cell<rpmb> dev{};
  bytes key = make_key();
  const test_cell<bytes> backing{bytes(16 * 1024)};

  void SetUp() override { ASSERT_TRUE(dev->try_init(*backing, rpmb_config{4})); }

  rpmb_frame call1(const rpmb_frame &req) const {
    rpmb_frame resp;
    auto n = dev->transact(reloco::span<const rpmb_frame>(&req, 1), reloco::span<rpmb_frame>(&resp, 1));
    EXPECT_TRUE(n);
    return resp;
  }

  // Result-read after a write-type request.
  rpmb_frame result() const {
    rpmb_frame q;
    q.set_req_resp(rpmb_req::read_result);
    return call1(q);
  }

  void program_key() const {
    rpmb_frame q;
    q.set_req_resp(rpmb_req::program_key);
    q.set_key_mac(key);
    rpmb_frame none;
    auto n = dev->transact(reloco::span<const rpmb_frame>(&q, 1), reloco::span<rpmb_frame>(&none, 1));
    ASSERT_TRUE(n);
    EXPECT_EQ(*n, 0u);
  }

  std::uint32_t counter() const {
    rpmb_frame q;
    q.set_req_resp(rpmb_req::read_counter);
    return call1(q).write_counter();
  }

  // Builds an authenticated write of `count` blocks filled with `fill` at `addr`, using counter `ctr`.
  std::vector<rpmb_frame> write_req(std::uint32_t addr, unsigned count, std::uint8_t fill, std::uint32_t ctr,
                                    const bytes &k) const {
    std::vector<rpmb_frame> fr(count);
    for (auto &f : fr) {
      f.set_req_resp(rpmb_req::write_data);
      f.set_address(addr);
      f.set_block_count(count);
      f.set_write_counter(ctr);
      bytes d(256, fill);
      f.set_data(d);
    }
    const bytes mac = hmac(k, fr);
    fr.at(fr.size() - 1).set_key_mac(mac);
    return fr;
  }

  rpmb_result send_write(const std::vector<rpmb_frame> &fr) const {
    rpmb_frame none;
    auto n = dev->transact(reloco::span<const rpmb_frame>(fr.data(), fr.size()), reloco::span<rpmb_frame>(&none, 1));
    EXPECT_TRUE(n);
    return static_cast<rpmb_result>(result().result() & 0x7f);
  }

  std::vector<rpmb_frame> read_blocks(std::uint32_t addr, unsigned count) const {
    rpmb_frame q;
    q.set_req_resp(rpmb_req::read_data);
    q.set_address(addr);
    q.set_block_count(count);
    bytes nonce(16, 0x5a);
    q.set_nonce(nonce);
    std::vector<rpmb_frame> resp(count == 0 ? 1 : count);
    auto n = dev->transact(reloco::span<const rpmb_frame>(&q, 1), reloco::span<rpmb_frame>(resp.data(), resp.size()));
    EXPECT_TRUE(n);
    resp.resize(n ? *n : 0);
    return resp;
  }
};

} // namespace

TEST(RpmbInit, RejectsBadConfigAndUninitialised) {
  rpmb dev;
  rpmb_frame q;
  q.set_req_resp(rpmb_req::read_counter);
  rpmb_frame r;
  EXPECT_FALSE(dev.transact(reloco::span<const rpmb_frame>(&q, 1), reloco::span<rpmb_frame>(&r, 1)));
  bytes tiny(100);
  const test_cell<bytes> ok{bytes(4096)};
  EXPECT_FALSE(dev.try_init(tiny, rpmb_config{4}));
  EXPECT_FALSE(dev.try_init(*ok, rpmb_config{0}));
  EXPECT_TRUE(dev.try_init(*ok, rpmb_config{4}));
  EXPECT_EQ(dev.block_count(), 16u);
}

TEST_F(rpmb_fixture, NoKeyBeforeProgramming) {
  rpmb_frame r = [&] {
    rpmb_frame q;
    q.set_req_resp(rpmb_req::read_counter);
    return call1(q);
  }();
  EXPECT_EQ(r.result(), static_cast<std::uint32_t>(rpmb_result::key_not_programmed));
  EXPECT_FALSE(dev->key_programmed());
}

TEST_F(rpmb_fixture, ProgramKeyOnce) {
  program_key();
  auto r = result();
  EXPECT_EQ(r.req_resp(), 0x0100u);
  EXPECT_EQ(r.result(), 0u);
  EXPECT_TRUE(dev->key_programmed());
  program_key();
  EXPECT_EQ(result().result(), static_cast<std::uint32_t>(rpmb_result::general_failure));
}

TEST_F(rpmb_fixture, ReadCounterIsAuthenticatedAndEchoesNonce) {
  program_key();
  rpmb_frame q;
  q.set_req_resp(rpmb_req::read_counter);
  bytes nonce(16, 0x11);
  q.set_nonce(nonce);
  auto r = call1(q);
  EXPECT_EQ(r.req_resp(), 0x0200u);
  EXPECT_EQ(r.write_counter(), 0u);
  const auto nonce_out = r.nonce();
  for (std::size_t i = 0; i < 16; ++i)
    EXPECT_EQ(nonce_out[i], 0x11);
  auto expect = hmac(key, {r});
  const auto mac_out = r.key_mac();
  for (std::size_t i = 0; i < 32; ++i)
    EXPECT_EQ(mac_out[i], expect.at(i));
}

TEST_F(rpmb_fixture, WriteThenReadBack) {
  program_key();
  EXPECT_EQ(send_write(write_req(2, 2, 0xc3, 0, key)), rpmb_result::ok);
  EXPECT_EQ(counter(), 1u);
  auto r = result();
  EXPECT_EQ(r.req_resp(), 0x0300u);
  EXPECT_EQ(r.write_counter(), 1u);

  auto blocks = read_blocks(2, 2);
  ASSERT_EQ(blocks.size(), 2u);
  const auto d0 = blocks.at(0).data();
  const auto d1 = blocks.at(1).data();
  EXPECT_EQ(d0[0], 0xc3);
  EXPECT_EQ(d1[255], 0xc3);
  EXPECT_EQ(blocks.at(1).req_resp(), 0x0400u);
  auto expect = hmac(key, blocks); // the MAC sits in the last frame; its own MAC field is not hashed
  const auto last_mac = blocks.at(1).key_mac();
  for (std::size_t i = 0; i < 32; ++i)
    EXPECT_EQ(last_mac[i], expect.at(i));
  reloco::array<std::uint8_t, 1> raw = {};
  ASSERT_TRUE(dev->try_peek(2, reloco::span<std::uint8_t>(raw)));
  EXPECT_EQ(raw[0], 0xc3);
}

TEST_F(rpmb_fixture, BadMacRejected) {
  program_key();
  auto bad = make_key();
  bad.at(0) ^= 1;
  EXPECT_EQ(send_write(write_req(0, 1, 1, 0, bad)), rpmb_result::auth_failure);
  EXPECT_EQ(counter(), 0u);
}

TEST_F(rpmb_fixture, ReplayRejectedByCounter) {
  program_key();
  auto req = write_req(0, 1, 7, 0, key);
  EXPECT_EQ(send_write(req), rpmb_result::ok);
  EXPECT_EQ(send_write(req), rpmb_result::counter_failure);
  EXPECT_EQ(counter(), 1u);
}

TEST_F(rpmb_fixture, AddressAndSizeChecks) {
  program_key();
  EXPECT_EQ(send_write(write_req(63, 2, 1, 0, key)), rpmb_result::address_failure); // 64 blocks total
  EXPECT_EQ(send_write(write_req(0, 5, 1, 0, key)), rpmb_result::general_failure);  // max_blocks = 4
  auto zero = write_req(0, 1, 1, 0, key);
  zero.at(0).set_block_count(0);
  EXPECT_EQ(send_write(zero), rpmb_result::general_failure);
  auto r = read_blocks(64, 1);
  ASSERT_EQ(r.size(), 1u);
  EXPECT_EQ(r.at(0).result(), static_cast<std::uint32_t>(rpmb_result::address_failure));
}

TEST_F(rpmb_fixture, ReadBeforeKeyFails) {
  auto r = read_blocks(0, 1);
  EXPECT_EQ(r.at(0).result(), static_cast<std::uint32_t>(rpmb_result::key_not_programmed));
}

TEST_F(rpmb_fixture, InjectedWriteFailure) {
  program_key();
  dev->inject_write_failure(true);
  EXPECT_EQ(send_write(write_req(0, 1, 9, 0, key)), rpmb_result::write_failure);
  EXPECT_EQ(counter(), 0u);
  EXPECT_EQ(send_write(write_req(0, 1, 9, 0, key)), rpmb_result::ok); // one-shot
}

TEST_F(rpmb_fixture, CounterExpiry) {
  program_key();
  dev->set_write_counter(0xffff'ffffu);
  rpmb_frame q;
  q.set_req_resp(rpmb_req::read_counter);
  EXPECT_NE(call1(q).result() & rpmb_counter_expired, 0u);
  EXPECT_EQ(send_write(write_req(0, 1, 1, 0xffff'ffffu, key)), rpmb_result::write_failure);
}

TEST_F(rpmb_fixture, FactoryResetAndPoke) {
  program_key();
  EXPECT_EQ(send_write(write_req(0, 1, 5, 0, key)), rpmb_result::ok);
  EXPECT_FALSE(dev->try_poke(1 << 20, 0));
  dev->factory_reset();
  EXPECT_FALSE(dev->key_programmed());
  EXPECT_EQ(dev->write_counter(), 0u);
}

TEST_F(rpmb_fixture, ResultReadWithoutPendingIsFailure) {
  EXPECT_EQ(result().result(), static_cast<std::uint32_t>(rpmb_result::general_failure));
}

TEST_F(rpmb_fixture, KeyGetSetClear) {
  reloco::array<std::uint8_t, 32> out = {};
  EXPECT_FALSE(dev->try_get_key(reloco::span<std::uint8_t>(out))); // not programmed
  EXPECT_FALSE(dev->try_set_key(reloco::span<const std::uint8_t>(key.data(), 16)));
  ASSERT_TRUE(dev->try_set_key(key));
  EXPECT_TRUE(dev->key_programmed());
  ASSERT_TRUE(dev->try_get_key(reloco::span<std::uint8_t>(out)));
  EXPECT_EQ(out[0], key.at(0));
  EXPECT_EQ(out[31], key.at(31));
  // The injected key authenticates writes exactly like a protocol-programmed one.
  EXPECT_EQ(send_write(write_req(0, 1, 3, 0, key)), rpmb_result::ok);
  dev->clear_key();
  EXPECT_FALSE(dev->key_programmed());
  EXPECT_EQ(dev->write_counter(), 1u);
}

TEST_F(rpmb_fixture, ProgrammedKeyIsReadable) {
  program_key();
  reloco::array<std::uint8_t, 32> out = {};
  ASSERT_TRUE(dev->try_get_key(reloco::span<std::uint8_t>(out)));
  EXPECT_EQ(out[5], key.at(5));
}
