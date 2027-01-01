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
#include <vector>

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
  std::vector<frame> answers{};
  std::uint32_t last_write_result = 0;
  std::uint32_t last_type = 0;
  std::uint32_t last_address = 0;
  // What an attacker on the bus does.
  std::size_t flip = 0; ///< This byte of the next answer.
  bool replay = false;  ///< Answers with what it kept.
  bool keep = false;
  std::vector<frame> kept{};
  bool fail_receive = false;
  unsigned hold = 0;    ///< Keeps so many of the next writes, and says that they failed.
  bool deliver = false; ///< Lets the one that was kept through before the next write.
  std::vector<frame> held{};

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
  static reloco::sha256_digest mac_of(const key_bytes &key, const std::vector<frame> &all) {
    reloco::hmac_sha256_hasher h(key.as_span());
    for (const frame &f : all)
      h.update(f.as_span().subspan(228, 284));
    return h.finish().value_or(reloco::sha256_digest{});
  }
  static void sign(const key_bytes &key, std::vector<frame> &all) {
    const auto mac = mac_of(key, all);
    all.at(all.size() - 1).as_span().subspan(196, 32).copy_from(mac.as_span());
  }

  std::size_t at_once = 1;     ///< Blocks in one write, and in one read.
  bool only_one_works = false; ///< As some controllers.
  unsigned sent = 0;           ///< How many transfers there were.

  [[nodiscard]] std::size_t rpmb_most_written() const noexcept { return at_once; }
  [[nodiscard]] std::size_t rpmb_most_read() const noexcept { return at_once; }

  void do_write(const std::vector<frame> &in) {
    const frame &last = in.at(in.size() - 1);
    const std::uint32_t address = get(last, 504, 2);
    const auto right = mac_of(key, in);
    const bool same = right.as_span().compare(last.as_span().subspan(196, 32)) == 0;
    last_write_result = !has_key                              ? 7
                        : expired                             ? 0x85
                        : !same                               ? 2
                        : get(last, 500, 4) != counter        ? 3
                        : address + in.size() > blocks.size() ? 4
                        : in.size() > at_once                 ? 1
                        : get(in.at(0), 506, 2) != in.size()  ? 1
                                                              : 0;
    if (last_write_result == 0) {
      for (std::size_t i = 0; i < in.size(); ++i)
        blocks[address + i].as_span().copy_from(in.at(i).as_span().subspan(228, 256));
      ++counter;
    }
    last_type = 3;
    last_address = address;
  }

  reloco::result<void> rpmb_send(reloco::span<const std::byte> bytes, bool reliable) noexcept {
    ++sent;
    std::vector<frame> all(bytes.size() / 512);
    for (std::size_t i = 0; i < all.size(); ++i)
      all.at(i).as_span().copy_from(bytes.subspan(i * 512, 512));
    if (all.empty() || (only_one_works && all.size() != 1))
      return reloco::unexpected(error::timed_out);
    const frame &in = all.at(0);
    const std::uint32_t type = get(in, 510, 2);
    const std::uint32_t address = get(in, 504, 2);
    answers.clear();
    const std::uint32_t end = expired ? 0x80 : 0;
    std::uint32_t result = has_key ? end : 7;
    EXPECT_EQ(reliable, type == 1 || type == 3);
    frame answer{};
    switch (type) {
    case 1:
      last_write_result = has_key ? 1 : 0;
      if (!has_key)
        key.as_span().copy_from(in.as_span().subspan(196, 32));
      has_key = true;
      last_type = type;
      return {};
    case 3:
      if (hold != 0) {
        --hold;
        held = all;
        last_type = type;
        last_write_result = 5;
        return {};
      }
      if (deliver) {
        deliver = false;
        const std::vector<frame> old = held;
        do_write(old);
        return {};
      }
      do_write(all);
      return {};
    case 2:
      put(answer, 500, 4, counter);
      break;
    case 4: {
      const std::size_t count = get(in, 506, 2);
      EXPECT_TRUE(count != 0);
      if (result == end && address + count > blocks.size())
        result = 4 | end;
      for (std::size_t i = 0; i < count; ++i) {
        answer = {};
        if (address + i < blocks.size())
          answer.as_span().subspan(228, 256).copy_from(blocks[address + i].as_span());
        put(answer, 504, 2, address);
        put(answer, 506, 2, static_cast<std::uint32_t>(count));
        answer.as_span().subspan(484, 16).copy_from(in.as_span().subspan(484, 16));
        put(answer, 508, 2, result);
        put(answer, 510, 2, type << 8);
        answers.push_back(answer);
      }
      sign(key, answers);
      return {};
    }
    case 5:
      put(answer, 510, 2, last_type << 8);
      put(answer, 508, 2, last_write_result);
      if (last_type == 3) {
        put(answer, 500, 4, counter);
        put(answer, 504, 2, last_address);
      }
      answers.push_back(answer);
      if (last_type == 3)
        sign(key, answers);
      return {};
    default:
      ADD_FAILURE() << type;
    }
    answer.as_span().subspan(484, 16).copy_from(in.as_span().subspan(484, 16));
    put(answer, 508, 2, result);
    put(answer, 510, 2, type << 8);
    answers.push_back(answer);
    sign(key, answers);
    return {};
  }
  reloco::result<void> rpmb_receive(reloco::span<std::byte> out) noexcept {
    if (fail_receive || (only_one_works && out.size() != 512))
      return reloco::unexpected(error::io_error);
    if (keep)
      kept = answers;
    keep = false;
    if (replay)
      answers = kept;
    if (answers.size() * 512 != out.size())
      return reloco::unexpected(error::timed_out);
    if (flip != 0)
      answers.at(0)[flip] ^= std::byte{1};
    flip = 0;
    for (std::size_t i = 0; i < answers.size(); ++i)
      out.subspan(i * 512, 512).copy_from(answers.at(i).as_span());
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
  reloco::result<reloco::sha256_digest> mac_frames(reloco::span<const std::byte> frames) const noexcept {
    return key.mac_frames(frames);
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

// CVE-2020-13799: a write that seems to have failed comes through later, in the place of another one.
TEST_F(Rpmb, IsNotDeceivedByAWriteThatWasHeldBack) {
  store s(*device, env);
  block first{}, second{}, got{};
  first.fill(std::byte{1});
  second.fill(std::byte{2});
  device->hold = 99;
  EXPECT_FALSE(s.write(3, first));
  device->hold = 0;
  device->deliver = true;
  ASSERT_TRUE(s.write(3, second));
  ASSERT_TRUE(s.read(3, got));
  EXPECT_EQ(got, second);
}

/** The blocks @p seed, @p seed + 1, ... */
std::vector<std::byte> blocks_of(std::size_t count, unsigned seed) {
  std::vector<std::byte> out(count * 256);
  for (std::size_t i = 0; i < out.size(); ++i)
    out.at(i) = static_cast<std::byte>((seed + i / 256) & 0xFF);
  return out;
}

TEST_F(Rpmb, WritesSeveralBlocksAtOnce) {
  device->at_once = 4;
  store s(*device, env);
  EXPECT_EQ(s.most_written(), 4u);
  std::vector<std::byte> frames(4 * 512), got(6 * 256);
  const auto four = blocks_of(4, 1);
  ASSERT_TRUE(s.write(2, four, frames));
  const auto three = blocks_of(3, 50), five = blocks_of(5, 1);
  ASSERT_TRUE(s.write(1, three, frames));
  EXPECT_EQ(device->counter, 2u);
  ASSERT_TRUE(s.read(0, got, frames)); // in two pieces
  const reloco::array<std::uint8_t, 6> expected{{0, 50, 51, 52, 3, 4}};
  for (std::size_t i = 0; i < 6; ++i)
    EXPECT_EQ(got.at(i * 256 + 9), static_cast<std::byte>(expected[i])) << i;
  std::vector<std::byte> again(6 * 256);
  ASSERT_TRUE(s.read(0, again, reloco::span<std::byte>(frames).first(512))); // in six
  EXPECT_EQ(again, got);

  EXPECT_EQ(error_of(s.write(0, five, frames)), error::invalid_argument);
  EXPECT_EQ(error_of(s.write(0, four, reloco::span<std::byte>(frames).first(3 * 512))), error::invalid_argument);
  EXPECT_EQ(error_of(s.write(5, four, frames)), error::out_of_range);
  EXPECT_EQ(error_of(s.write(0xFFFE, four, frames)), error::out_of_range);
  EXPECT_EQ(error_of(s.read(5, got, frames)), error::out_of_range);
  device->flip = 300;                  // in the first of several frames
  EXPECT_TRUE(s.read(0, got, frames)); // it asks again, one at a time
  EXPECT_EQ(again, got);
}

TEST_F(Rpmb, WorksWithAControllerThatTakesOneBlockOnly) {
  for (const bool reads_first : {true, false}) {
    *device = {};
    SetUp();
    device->at_once = 4;
    device->only_one_works = true;
    store s(*device, env);
    std::vector<std::byte> frames(4 * 512), got(4 * 256);
    const auto four = blocks_of(4, 1);
    if (reads_first) {
      ASSERT_TRUE(s.read(0, got, frames));
    } else {
      EXPECT_FALSE(s.write(2, four, frames));
      EXPECT_EQ(device->counter, 0u);
    }
    EXPECT_EQ(s.most_written(), 1u);
    EXPECT_EQ(s.most_read(), 1u);
    for (std::uint16_t i = 0; i < 4; ++i)
      ASSERT_TRUE(
          s.write(static_cast<std::uint16_t>(2 + i), reloco::span<const std::byte>(four).subspan(i * 256u, 256)));
    ASSERT_TRUE(s.read(2, got, frames));
    EXPECT_EQ(got, four);
  }
}

TEST_F(Rpmb, KeepsTheCounter) {
  store s(*device, env);
  const block data{};
  ASSERT_TRUE(s.write(0, data)); // asks for the counter, and looks at the block: this is the first write
  device->sent = 0;
  ASSERT_TRUE(s.write(0, data));
  EXPECT_EQ(device->sent, 2u); // the write, and its result
  store other(*device, env);
  ASSERT_TRUE(other.write(1, data)); // now the counter is not what s thinks
  EXPECT_TRUE(s.write(0, data));
  EXPECT_EQ(device->counter, 4u);
}

TEST_F(Rpmb, TriesAgainAfterAFailure) {
  store s(*device, env);
  block data{}, got{};
  data.fill(std::byte{7});
  device->hold = 2;
  ASSERT_TRUE(s.write(5, data));
  ASSERT_TRUE(s.read(5, got));
  EXPECT_EQ(got, data);
  EXPECT_EQ(device->counter, 1u);
}

// The same after writes that went well, when the counter is known.
TEST_F(Rpmb, IsNotDeceivedLaterEither) {
  store s(*device, env);
  block first{}, second{}, got{};
  first.fill(std::byte{1});
  second.fill(std::byte{2});
  ASSERT_TRUE(s.write(3, got));
  ASSERT_TRUE(s.write(3, got));
  device->hold = 99;
  EXPECT_FALSE(s.write(3, first));
  device->hold = 0;
  device->deliver = true;
  ASSERT_TRUE(s.write(3, second));
  ASSERT_TRUE(s.read(3, got));
  EXPECT_EQ(got, second);
}

// Nobody can drop a write and answer with the success of an older one.
TEST_F(Rpmb, RefusesTheSuccessOfAnotherWrite) {
  store s(*device, env);
  block data{};
  ASSERT_TRUE(s.write(3, data));
  device->keep = true;
  ASSERT_TRUE(s.write(3, data));
  data.fill(std::byte{1});
  device->hold = 99;
  device->replay = true;
  EXPECT_FALSE(s.write(3, data));
  EXPECT_EQ(device->counter, 2u);
}

// As above, but the host was started again in between, and the older write goes to another block.
TEST_F(Rpmb, SettlesWhatTheLastRunLeft) {
  block first{}, second{}, got{};
  first.fill(std::byte{1});
  second.fill(std::byte{2});
  for (const std::uint16_t where : {std::uint16_t{3}, std::uint16_t{4}}) {
    {
      store s(*device, env);
      device->hold = 99;
      EXPECT_FALSE(s.write(where, first));
      device->hold = 0;
    }
    device->deliver = true;
    store s(*device, env);
    ASSERT_TRUE(s.write(3, second));
    ASSERT_TRUE(s.read(3, got));
    EXPECT_EQ(got, second);
    const std::uint32_t counter = device->counter;
    device->do_write(device->held); // and never again
    EXPECT_EQ(device->counter, counter);
  }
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
