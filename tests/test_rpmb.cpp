// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/boot/rollback_counter.hpp>
#include <structo/hw/rpmb.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/digest.hpp>
#include <reloco/secret.hpp>

#include <cstdint>

using namespace structo;
using reloco::error;

namespace {

using key_bytes = hw::rpmb_key::bytes;
using frame = reloco::array<std::byte, 512>;

key_bytes test_key(unsigned seed) {
  key_bytes out{};
  for (std::size_t i = 0; i < out.size(); ++i)
    out[i] = static_cast<std::byte>((seed * 7 + i) & 0xFF);
  return out;
}

/** The RPMB of a device, after JESD84-B51. */
struct rpmb_device {
  key_bytes key{};
  bool has_key = false;
  std::uint32_t counter = 0;
  bool expired = false;
  reloco::array<reloco::array<std::byte, 256>, 8> blocks{};
  frame answer{};
  std::uint32_t last_write_result = 0;
  std::uint32_t last_type = 0;
  std::uint32_t last_address = 0;
  // What an attacker on the bus does.
  std::size_t flip = 0; ///< This byte of the next answer.
  bool replay = false;  ///< Answers with what it kept.
  bool keep = false;
  frame kept{};
  bool fail_receive = false;

  static std::uint32_t get(const frame &f, std::size_t at, std::size_t n) {
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < n; ++i)
      v = (v << 8) | std::to_integer<std::uint32_t>(f[at + i]);
    return v;
  }
  static void put(frame &f, std::size_t at, std::size_t n, std::uint32_t v) {
    for (std::size_t i = n; i-- != 0; v >>= 8)
      f[at + i] = static_cast<std::byte>(v & 0xFF);
  }
  static reloco::sha256_digest mac(const key_bytes &key, const frame &f) {
    return reloco::hmac_sha256(key.as_span(), f.as_span().subspan(228, 284)).value_or(reloco::sha256_digest{});
  }
  static void sign(const key_bytes &key, frame &f) { f.as_span().subspan(196, 32).copy_from(mac(key, f).as_span()); }

  reloco::result<void> rpmb_send(reloco::span<const std::byte> bytes, bool reliable) noexcept {
    frame in{};
    in.as_span().copy_from(bytes);
    const std::uint32_t type = get(in, 510, 2);
    const std::uint32_t address = get(in, 504, 2);
    answer = {};
    const std::uint32_t end = expired ? 0x80 : 0;
    std::uint32_t result = has_key ? end : 7;
    EXPECT_EQ(reliable, type == 1 || type == 3);
    switch (type) {
    case 1:
      last_write_result = has_key ? 1 : 0;
      if (!has_key)
        key.as_span().copy_from(in.as_span().subspan(196, 32));
      has_key = true;
      last_type = type;
      return {};
    case 3: {
      const bool same = mac(key, in).as_span()[0] == in[196] && mac(key, in).as_span()[31] == in[227];
      last_write_result = !has_key                     ? 7
                          : expired                    ? 0x85
                          : !same                      ? 2
                          : get(in, 500, 4) != counter ? 3
                          : address >= blocks.size()   ? 4
                                                       : 0;
      if (last_write_result == 0) {
        blocks[address].as_span().copy_from(in.as_span().subspan(228, 256));
        ++counter;
      }
      last_type = type;
      last_address = address;
      return {};
    }
    case 2:
      put(answer, 500, 4, counter);
      break;
    case 4:
      if (result == end && address >= blocks.size())
        result = 4 | end;
      else
        answer.as_span().subspan(228, 256).copy_from(blocks[address].as_span());
      put(answer, 504, 2, address);
      break;
    case 5:
      put(answer, 510, 2, last_type << 8);
      put(answer, 508, 2, last_write_result);
      if (last_type == 3) {
        put(answer, 500, 4, counter);
        put(answer, 504, 2, last_address);
        sign(key, answer);
      }
      return {};
    default:
      ADD_FAILURE() << type;
    }
    answer.as_span().subspan(484, 16).copy_from(in.as_span().subspan(484, 16));
    put(answer, 508, 2, result);
    put(answer, 510, 2, type << 8);
    sign(key, answer);
    return {};
  }
  reloco::result<void> rpmb_receive(reloco::span<std::byte> out) noexcept {
    if (fail_receive)
      return reloco::unexpected(error::io_error);
    if (keep)
      kept = answer;
    keep = false;
    if (replay)
      answer = kept;
    if (flip != 0)
      answer[flip] ^= std::byte{1};
    flip = 0;
    out.copy_from(answer.as_span());
    return {};
  }
};

struct test_env {
  hw::rpmb_key key;
  reloco::cell<std::uint8_t> next{1};

  explicit test_env(unsigned seed)
      : key(reloco::secret<key_bytes>::init_with([&](key_bytes &k) { k = test_key(seed); })) {}
  reloco::result<reloco::sha256_digest> mac(reloco::span<const std::byte> message) const noexcept {
    return key.mac(message);
  }
  reloco::result<void> random(reloco::span<std::byte> out) const noexcept {
    for (std::byte &b : out) {
      b = static_cast<std::byte>(next.get());
      next.set(static_cast<std::uint8_t>(next.get() * 5 + 3));
    }
    return {};
  }
};

using store = hw::rpmb<rpmb_device, test_env>;
using block = reloco::array<std::byte, 256>;

template <typename T> error error_of(const reloco::result<T> &r) { return r ? error{} : r.error(); }

class Rpmb : public ::testing::Test {
protected:
  void SetUp() override {
    device->key = test_key(1);
    device->has_key = true;
  }
  const test_cell<rpmb_device> device{};
  const test_env env{1};
};

TEST_F(Rpmb, WritesAndReads) {
  store s(*device, env);
  block data{};
  data.fill(std::byte{0x5A});
  ASSERT_TRUE(s.write(3, data));
  ASSERT_TRUE(s.write(4, data));
  EXPECT_EQ(s.write_counter().value_or(0), 2u);
  block got{};
  ASSERT_TRUE(s.read(3, got));
  EXPECT_EQ(got, data);
  ASSERT_TRUE(s.read(5, got));
  EXPECT_EQ(got, block{});
  EXPECT_EQ(error_of(s.read(8, got)), error::out_of_range);
  EXPECT_EQ(error_of(s.write(8, data)), error::out_of_range);
  EXPECT_EQ(error_of(s.read(3, got.as_span().first(10))), error::invalid_argument);
}

TEST_F(Rpmb, ProgramsTheKeyOnce) {
  device->has_key = false;
  store s(*device, env);
  block data{};
  EXPECT_EQ(error_of(s.write_counter()), error::invalid_state);
  EXPECT_EQ(error_of(s.write(0, data)), error::invalid_state);
  ASSERT_TRUE(s.program_key(test_key(1).as_span()));
  ASSERT_TRUE(s.write(0, data));
  EXPECT_EQ(error_of(s.program_key(test_key(2).as_span())), error::io_error);
}

TEST_F(Rpmb, NoticesAWrongKeyAndForgedAnswers) {
  const test_env stranger(2);
  store other(*device, stranger);
  block data{};
  EXPECT_EQ(error_of(other.read(0, data)), error::security_violation);
  EXPECT_EQ(error_of(other.write(0, data)), error::security_violation);
  EXPECT_EQ(device->counter, 0u);

  store s(*device, env);
  for (const std::size_t at :
       {std::size_t{196}, std::size_t{227}, std::size_t{230}, std::size_t{490}, std::size_t{505}}) {
    device->flip = at;
    EXPECT_EQ(error_of(s.read(0, data)), error::security_violation) << at;
  }
  // An old answer, signed as it is, does not have the nonce.
  device->keep = true;
  ASSERT_TRUE(s.read(0, data));
  data.fill(std::byte{1});
  ASSERT_TRUE(s.write(0, data));
  device->replay = true;
  EXPECT_EQ(error_of(s.read(0, data)), error::security_violation);
}

TEST_F(Rpmb, PassesErrorsOn) {
  store s(*device, env);
  block data{};
  device->fail_receive = true;
  EXPECT_EQ(error_of(s.write(0, data)), error::io_error);
  device->fail_receive = false;
  ASSERT_TRUE(s.write(0, data));
  device->expired = true;
  EXPECT_EQ(error_of(s.write(0, data)), error::no_space);
  EXPECT_TRUE(s.read(0, data)); // still
}

TEST_F(Rpmb, CountsRollbacks) {
  store s(*device, env);
  boot::rpmb_rollback_counter counter(s, 2);
  EXPECT_EQ(counter.read().value_or(99), 0u);
  ASSERT_TRUE(counter.advance_to(70000));
  EXPECT_EQ(counter.read().value_or(0), 70000u);
  const std::uint32_t writes = device->counter;
  ASSERT_TRUE(counter.advance_to(5));
  ASSERT_TRUE(counter.advance_to(70000));
  EXPECT_EQ(device->counter, writes);
  EXPECT_EQ(counter.read().value_or(0), 70000u);
  boot::rpmb_rollback_counter other(s, 3);
  device->blocks[3][200] = std::byte{1};
  EXPECT_EQ(error_of(other.read()), error::bad_message);
  EXPECT_EQ(error_of(other.advance_to(1)), error::bad_message);
}

} // namespace
