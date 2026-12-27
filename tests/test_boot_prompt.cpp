// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "test_cell.hpp"
#include <gtest/gtest.h>
#include <reloco/lifetime.hpp>
#include <structo/bootldr/boot_prompt.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/inline_string.hpp>
#include <reloco/optional_ref.hpp>

using namespace structo;
using namespace structo::bootldr;

namespace {

// A UART whose scheduled keys arrive once a shared clock reaches `key_at`: the clock and the UART share only the
// time, so the prompt's clock never reaches into the UART it reads.
struct RELOCO_POINTER fake_uart {
  reloco::array<std::uint8_t, 32> rxbuf{};
  std::size_t rx_head = 0, rx_tail = 0;
  reloco::inline_string<256> tx;
  reloco::optional<const reloco::cell<std::uint64_t> &> clock{};
  std::uint64_t key_at = ~std::uint64_t{0};
  reloco::string_view keys;

  fake_uart() = default;
  fake_uart(const reloco::cell<std::uint64_t> &time RELOCO_LIFETIMEBOUND, std::uint64_t at,
            reloco::string_view typed RELOCO_LIFETIMEBOUND)
      : clock(time), key_at(at), keys(typed) {}

  bool rx_empty() const { return rx_head == rx_tail; }
  void push(std::uint8_t b) { rxbuf[rx_tail++] = b; }
  void release() {
    if (clock && clock->get() >= key_at) {
      for (char k : keys)
        push(static_cast<std::uint8_t>(k));
      key_at = ~std::uint64_t{0};
    }
  }
};

} // namespace

template <> struct structo::hw::uart_traits<fake_uart> {
  static reloco::result<void> configure(fake_uart &, const hw::uart_config &) noexcept { return {}; }
  static reloco::result<bool> tx_ready(fake_uart &) noexcept { return true; }
  static reloco::result<bool> rx_ready(fake_uart &b) noexcept {
    b.release();
    return !b.rx_empty();
  }
  static reloco::result<void> try_put_byte(fake_uart &b, std::uint8_t v) noexcept {
    (void)b.tx.try_push_back(static_cast<char>(v));
    return {};
  }
  static reloco::result<std::uint8_t> try_get_byte(fake_uart &b) noexcept {
    b.release();
    if (b.rx_empty())
      return reloco::unexpected(reloco::error::try_again);
    return b.rxbuf[b.rx_head++];
  }
};

namespace {

// Virtual clock: every read advances 10 ms.
struct virtual_clock {
  reloco::cell<std::uint64_t> now{0};
  std::uint64_t operator()() const noexcept {
    now.set(now.get() + 10);
    return now.get();
  }
};

} // namespace

TEST(BootPrompt, KeyWithinTimeoutIsAccepted) {
  const test_cell<virtual_clock> clk{};
  fake_uart dev{clk->now, 1500, " "};
  auto r = boot_prompt(hw::uart_ref(dev), *clk);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, prompt_result::key_pressed);
  EXPECT_LT(clk->now.get(), 1700u);
  EXPECT_TRUE(dev.tx.contains("Press SPACE to boot (3)"));
  EXPECT_TRUE(dev.tx.contains("(2)"));
}

TEST(BootPrompt, TimesOutWithoutKey) {
  const test_cell<virtual_clock> clk{};
  fake_uart dev;
  boot_prompt_options o;
  o.timeout_ms = 1000;
  auto r = boot_prompt(hw::uart_ref(dev), *clk, o);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, prompt_result::timed_out);
  EXPECT_GE(clk->now.get(), 1000u);
  EXPECT_LT(clk->now.get(), 1100u);
}

TEST(BootPrompt, OtherKeysAreIgnored) {
  const test_cell<virtual_clock> clk{};
  fake_uart dev{clk->now, 100, "xyz\r"};
  boot_prompt_options o;
  o.timeout_ms = 500;
  auto r = boot_prompt(hw::uart_ref(dev), *clk, o);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, prompt_result::timed_out);
}

TEST(BootPrompt, CaseHandling) {
  {
    const test_cell<virtual_clock> clk{};
    fake_uart dev{clk->now, 100, "B"};
    boot_prompt_options o;
    o.key = 'b';
    auto r = boot_prompt(hw::uart_ref(dev), *clk, o);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(*r, prompt_result::key_pressed);
  }
  {
    const test_cell<virtual_clock> clk{};
    fake_uart dev{clk->now, 100, "B"};
    boot_prompt_options o;
    o.key = 'b';
    o.ignore_case = false;
    o.timeout_ms = 300;
    auto r = boot_prompt(hw::uart_ref(dev), *clk, o);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(*r, prompt_result::timed_out);
  }
}

TEST(BootPrompt, StaleInputIsFlushedUnlessDisabled) {
  {
    const test_cell<virtual_clock> clk{};
    fake_uart dev;
    dev.push(' '); // typed before the prompt appeared
    boot_prompt_options o;
    o.timeout_ms = 200;
    auto r = boot_prompt(hw::uart_ref(dev), *clk, o);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(*r, prompt_result::timed_out);
  }
  {
    virtual_clock clk;
    fake_uart dev;
    dev.push(' ');
    boot_prompt_options o;
    o.flush_input = false;
    auto r = boot_prompt(hw::uart_ref(dev), clk, o);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(*r, prompt_result::key_pressed);
  }
}

TEST(BootPrompt, PlainMessageWithoutCountdown) {
  const test_cell<virtual_clock> clk{};
  fake_uart dev;
  boot_prompt_options o;
  o.countdown = false;
  o.timeout_ms = 100;
  o.message = "Go?";
  auto r = boot_prompt(hw::uart_ref(dev), *clk, o);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(dev.tx, "Go?\r\n"); // write_string maps \n to \r\n
}

namespace {

// 32-bit, 1 kHz hardware counter that advances 10 ticks per read; the UART types its key once the ticks pass `key_at`.
struct hw_counter {
  const reloco::cell<std::uint64_t> &ticks;
};

} // namespace

template <> struct structo::hw::clock_traits<hw_counter> {
  static reloco::result<std::uint64_t> read_counter(hw_counter &c) noexcept {
    c.ticks.set(c.ticks.get() + 10);
    return c.ticks.get();
  }
  static std::uint64_t frequency_hz(hw_counter &) noexcept { return 1000; }
  static unsigned counter_bits(hw_counter &) noexcept { return 32; }
};

TEST(BootPrompt, TimedByClockReader) {
  reloco::cell<std::uint64_t> ticks{0};
  fake_uart dev{ticks, 1500, " "};
  hw_counter c{ticks};
  hw::clock_reader reader{hw::clock_ref{c}};
  ASSERT_TRUE(reader.reset().has_value());
  auto r = boot_prompt(hw::uart_ref(dev), reader);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, prompt_result::key_pressed);
}

TEST(BootPrompt, TimesOutWithAtomicClockReader) {
  reloco::cell<std::uint64_t> ticks{0};
  fake_uart dev;
  hw_counter c{ticks};
  hw::atomic_clock_reader reader{hw::clock_ref{c}};
  ASSERT_TRUE(reader.reset().has_value());
  boot_prompt_options o;
  o.timeout_ms = 500;
  auto r = boot_prompt(hw::uart_ref(dev), reader, o);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, prompt_result::timed_out);
}
