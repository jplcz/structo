// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "rpmb_test_device.hpp"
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

using namespace rpmb_test;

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

// The answer to the older write says which block it was for.
TEST_F(Rpmb, NoticesAWriteThatSomebodyElseLeft) {
  store s(*device, env), other(*device, env);
  block data{}, got{};
  ASSERT_TRUE(s.write(3, data));
  ASSERT_TRUE(s.write(3, data));
  data.fill(std::byte{1});
  device->hold = 99;
  EXPECT_FALSE(other.write(4, data));
  device->hold = 0;
  device->deliver = true;
  ASSERT_TRUE(s.write(3, data));
  ASSERT_TRUE(s.read(3, got));
  EXPECT_EQ(got, data);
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
  device->blocks.at(3)[200] = std::byte{1};
  EXPECT_EQ(error_of(other.read()), error::bad_message);
  EXPECT_EQ(error_of(other.advance_to(1)), error::bad_message);
}

} // namespace
