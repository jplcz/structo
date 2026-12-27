// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "register_model.hpp"
#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/arch/x86/smbus_ich.hpp>
#include <structo/hw/i2c_designware.hpp>
#include <structo/hw/i2c_eeprom.hpp>
#include <structo/hw/i2c_gpio.hpp>
#include <structo/hw/i2c_imx.hpp>
#include <structo/hw/i2c_ref.hpp>

#include <reloco/array.hpp>
#include <reloco/optional.hpp>

#include <cstdint>

using namespace structo;
using reloco::error;

namespace {

template <typename T> error error_of(const reloco::result<T> &r) { return r ? error{} : r.error(); }

/** A 24C04 (two addresses, 0x50 and 0x51) or, with 2-byte addresses, a 24C32 whose first KiB there is. */
struct eeprom_chip {
  static constexpr std::size_t size = 1024;
  reloco::array<std::uint8_t, size> memory{};
  bool wide = false;
  std::size_t page = 16;

  bool selected = false, reading = false, last_acknowledged = false, broken = false;
  std::size_t at = 0, received = 0, buffered = 0;
  reloco::array<std::uint8_t, 64> buffer{};
  unsigned busy = 0; // how many addresses it still ignores
  unsigned mistakes = 0;
  unsigned starts = 0;

  std::size_t address_bytes() const { return wide ? 2 : 1; }

  bool start(unsigned address, bool read) {
    ++starts;
    end_read();
    if (busy != 0) {
      --busy;
      return selected = false;
    }
    selected = wide ? address == 0x50 : address == 0x50 || address == 0x51;
    reading = read;
    if (selected && !wide)
      at = (at & 0xFF) | (address & 1) << 8;
    if (!read)
      received = buffered = 0;
    return selected;
  }
  bool write(std::uint8_t v) {
    mistakes += !selected || reading ? 1 : 0;
    if (broken && received == address_bytes())
      return false;
    if (received < address_bytes()) {
      at = wide ? ((at << 8) | v) & (size - 1) : (at & 0x100) | v;
      ++received;
      return true;
    }
    buffer[buffered++ % page] = v;
    return true;
  }
  std::uint8_t read() {
    mistakes += !selected || !reading ? 1 : 0;
    const std::uint8_t v = memory[at];
    at = (at + 1) % size;
    return v;
  }
  void acknowledge(bool yes) { last_acknowledged = yes; }
  /** The last byte of a reply is not to be acknowledged. */
  void end_read() {
    mistakes += selected && reading && last_acknowledged ? 1 : 0;
    last_acknowledged = false;
  }
  void stop() {
    end_read();
    if (selected && !reading && buffered != 0) {
      const std::size_t first = at / page * page;
      for (std::size_t i = 0; i < buffered; ++i) // goes round within the page
        memory[first + (at + i) % page] = buffer[i];
      busy = 3;
    }
    selected = false;
    buffered = 0;
  }
};

/** The two lines, and the chip's end of them. */
struct wires {
  eeprom_chip chip{};
  enum class state : std::uint8_t { none, address, write, read };
  state now = state::none;
  bool scl_high = true, sda_high = true, chip_high = true, acknowledged = false;
  unsigned bits = 0, shift = 0;
  unsigned stretch = 0, stretching = 0; // for how many looks at the clock
  unsigned held = 0;                    // clocks for which something else holds the data line

  bool data() const { return sda_high && chip_high && held == 0; }

  void scl(bool high) {
    if (high && !scl_high) {
      scl_high = true;
      stretching = stretch;
      rise();
    } else if (!high && scl_high) {
      scl_high = false;
      fall();
    }
  }
  void sda(bool high) {
    const bool was = data();
    sda_high = high;
    if (!scl_high || was == data())
      return;
    if (was) { // start
      now = state::address;
      bits = shift = 0;
    } else {
      chip.stop();
      now = state::none;
    }
  }
  bool scl() {
    if (scl_high && stretching != 0) {
      --stretching;
      return false;
    }
    return scl_high;
  }
  bool sda() { return data(); }
  void delay() {}

  void rise() {
    if (now == state::none)
      return;
    if (bits < 8 && now != state::read)
      shift = (shift << 1 | (data() ? 1u : 0u)) & 0xFF;
    else if (bits == 8 && now == state::read)
      chip.acknowledge(acknowledged = !data());
    ++bits;
  }
  void fall() {
    held -= held != 0 ? 1 : 0;
    if (now == state::none)
      return;
    if (bits == 8) {
      if (now == state::address)
        acknowledged = chip.start(shift >> 1, (shift & 1) != 0);
      else if (now == state::write)
        acknowledged = chip.write(static_cast<std::uint8_t>(shift));
      chip_high = now == state::read || !acknowledged;
    } else if (bits == 9) {
      chip_high = true;
      bits = 0;
      if (now == state::address)
        now = !acknowledged ? state::none : (shift & 1) != 0 ? state::read : state::write;
      else if (now == state::read && !acknowledged)
        now = state::none;
      if (now == state::read) {
        shift = chip.read();
        chip_high = (shift & 0x80) != 0;
      }
    } else if (now == state::read && bits != 0) {
      chip_high = (shift >> (7 - bits) & 1) != 0;
    }
  }
};

/** i.MX. */
struct imx_model {
  using word = std::uint16_t;
  eeprom_chip chip{};
  std::uint32_t control = 0, status = 0x81, received = 0, divider = 0;
  bool addressed = false, lose = false;
  unsigned mistakes = 0;

  std::uint32_t read(std::uint64_t a) {
    switch (a) {
    case 0x04:
      return divider;
    case 0x08:
      return control;
    case 0x0C:
      return status;
    default:
      break;
    }
    const std::uint32_t v = received;
    if ((control & 0x20) != 0 && (control & 0x10) == 0) { // master, receiving: the next byte
      received = chip.read();
      chip.acknowledge((control & 0x08) == 0);
      status |= 2;
    }
    return v;
  }
  void write(std::uint64_t a, std::uint32_t v) {
    if (a == 0x04) {
      divider = v;
    } else if (a == 0x08) {
      if ((control & 0x20) == 0 && (v & 0x20) != 0) {
        mistakes += (v & 0x80) == 0 || (status & 0x20) != 0 ? 1 : 0;
        status |= lose ? 0x12u : 0x20u;
        addressed = false;
      } else if ((control & 0x20) != 0 && (v & 0x20) == 0) {
        chip.stop();
        status &= ~0x20u;
      }
      if ((v & 0x04) != 0)
        addressed = false;
      control = v & ~0x04u;
    } else if (a == 0x0C) {
      status &= v | ~0x12u;
    } else if (a == 0x10) {
      mistakes += (control & 0xB0) != 0xB0 ? 1 : 0;
      const bool taken = addressed ? chip.write(static_cast<std::uint8_t>(v)) : chip.start(v >> 1, (v & 1) != 0);
      addressed = true;
      status = (status & ~1u) | (taken ? 0u : 1u) | 2;
    }
  }
};

/** DesignWare. */
struct designware_model {
  using word = std::uint32_t;
  static constexpr std::size_t depth = 16;
  eeprom_chip chip{};
  reloco::array<std::uint8_t, depth> fifo{};
  std::size_t queued = 0;
  std::uint32_t con = 0, target = 0, on = 0, raw = 0, source = 0;
  reloco::array<std::uint32_t, 4> counts{};
  bool started = false, reading = false;
  unsigned mistakes = 0;

  std::uint32_t read(std::uint64_t a) {
    switch (a) {
    case 0x10: {
      mistakes += queued == 0 ? 1 : 0;
      const std::uint8_t v = fifo[0];
      for (std::size_t i = 1; i < queued; ++i)
        fifo[i - 1] = fifo[i];
      --queued;
      return v;
    }
    case 0x34:
      return raw;
    case 0x40:
      raw = 0;
      return 0;
    case 0x54:
      raw &= ~0x40u;
      return 0;
    case 0x78:
      return static_cast<std::uint32_t>(queued);
    case 0x80:
      return source;
    case 0x9C:
      return on;
    case 0xF4:
      return (depth - 1) << 8 | (depth - 1) << 16;
    case 0xFC:
      return 0x4457'0140;
    default:
      return 0;
    }
  }
  void write(std::uint64_t a, std::uint32_t v) {
    if (a == 0x6C) {
      on = v & 1;
      if (on == 0) {
        mistakes += started && (raw & 0x40) == 0 ? 1 : 0;
        queued = 0;
        started = false;
      }
      return;
    }
    if (a == 0x10) {
      mistakes += on == 0 ? 1 : 0;
      if ((raw & 0x40) == 0)
        command(v);
      return;
    }
    mistakes += on != 0 ? 1 : 0; // the others must not be written while it runs
    if (a == 0x00)
      con = v;
    else if (a == 0x04)
      target = v;
    else if (a >= 0x14 && a <= 0x20)
      counts[(a - 0x14) / 4] = v;
  }
  void command(std::uint32_t v) {
    const bool read = (v & 0x100) != 0;
    if (!started || read != reading || (v & 0x400) != 0) {
      mistakes += (started && (v & 0x400) == 0) || (!started && (v & 0x400) != 0) ? 1 : 0;
      started = true;
      reading = read;
      if (!chip.start(target, read))
        return abort(1);
    }
    if (read) {
      if (queued == depth) {
        ++mistakes;
        return;
      }
      fifo[queued++] = chip.read();
      chip.acknowledge((v & 0x200) == 0);
    } else if (!chip.write(static_cast<std::uint8_t>(v))) {
      return abort(8);
    }
    if ((v & 0x200) != 0) {
      chip.stop();
      started = false;
      raw |= 0x200;
    }
  }
  void abort(std::uint32_t why) {
    chip.stop();
    started = false;
    source = why;
    raw |= 0x240;
  }
};

/** The ICH. Its first port is 0x400. */
struct ich_model {
  using word = std::uint8_t;
  eeprom_chip chip{};
  std::uint32_t status = 0, control = 0, block = 0;
  reloco::array<std::uint32_t, 4> r{}; // command, address, data 0 and 1
  bool reading = false;
  unsigned mistakes = 0;

  std::uint32_t read(std::uint64_t a) {
    switch (a - 0x400) {
    case 0: {
      const std::uint32_t v = status;
      status |= 0x40;
      return v;
    }
    case 2:
      return control;
    case 5:
      return r[2];
    case 6:
      return r[3];
    case 7:
      return block;
    default:
      return 0;
    }
  }
  void write(std::uint64_t a, std::uint32_t v) {
    switch (a - 0x400) {
    case 0:
      if ((v & status & 0x80) != 0 && reading) {
        block = chip.read();
        const bool last = (control & 0x20) != 0;
        chip.acknowledge(!last);
        if (last) {
          chip.stop();
          reading = false;
          status = (status & ~1u) | 0x82;
          v &= ~0x80u;
        }
        status &= ~(v & 0x7Fu);
        return;
      }
      status &= ~v | 1u;
      break;
    case 2:
      control = v & ~0x40u;
      if ((v & 0x40) != 0)
        run();
      break;
    case 3:
    case 4:
    case 5:
    case 6:
      r[a - 0x403] = v;
      break;
    default:
      break;
    }
  }
  void run() {
    mistakes += (status & 0x1F) != 0 ? 1 : 0;
    const std::uint32_t protocol = control >> 2 & 7;
    const bool from = (r[1] & 1) != 0 && protocol != 6;
    const auto byte = [](std::uint32_t v) { return static_cast<std::uint8_t>(v); };
    bool ok = chip.start(r[1] >> 1, from && protocol < 2);
    if (ok && protocol != 0) {
      if (protocol == 6) {
        ok = chip.write(byte(r[3])) && chip.start(r[1] >> 1, true);
        if (ok) {
          reading = true;
          block = chip.read();
          chip.acknowledge(true);
          status |= 0x81;
          return;
        }
      } else if (from) {
        if (protocol != 1)
          ok = chip.write(byte(r[0])) && chip.start(r[1] >> 1, true);
        if (ok)
          r[2] = chip.read();
        if (ok && protocol == 3)
          r[3] = (chip.acknowledge(true), chip.read());
        chip.acknowledge(false);
      } else {
        ok = chip.write(byte(r[0])) && (protocol < 2 || chip.write(byte(r[2]))) &&
             (protocol < 3 || chip.write(byte(r[3])));
      }
    }
    chip.stop();
    status |= ok ? 2u : 4u;
  }
};

/** A bus of each kind, and the chip on it. */
struct gpio_bench {
  gpio_bench() = default;
  gpio_bench(const gpio_bench &) = delete;
  gpio_bench &operator=(const gpio_bench &) = delete;
  test_cell<wires> lines{};
  ticking_env env{};
  test_cell<hw::i2c_gpio<wires>> bus{*lines, 100u};
  eeprom_chip &chip() const { return lines->chip; }
  unsigned mistakes() const { return lines->chip.mistakes; }
};
template <typename Model, typename Bus> struct controller_bench {
  controller_bench() = default;
  controller_bench(const controller_bench &) = delete;
  controller_bench &operator=(const controller_bench &) = delete;
  test_cell<register_model<Model>> regs{};
  ticking_env env{};
  test_cell<Bus> bus{io_space_ref<device_io_space>(*regs), env};
  eeprom_chip &chip() const { return regs->model.chip; }
  unsigned mistakes() const { return regs->mistakes + regs->model.mistakes + regs->model.chip.mistakes; }
};
struct ich_bench {
  ich_bench() = default;
  ich_bench(const ich_bench &) = delete;
  ich_bench &operator=(const ich_bench &) = delete;
  test_cell<register_model<ich_model>> regs{};
  ticking_env env{};
  test_cell<arch::x86::smbus_ich<ticking_env>> bus{io_space_ref<port_io_space>(*regs), std::uint16_t{0x400}, env};
  eeprom_chip &chip() const { return regs->model.chip; }
  unsigned mistakes() const { return regs->mistakes + regs->model.mistakes + regs->model.chip.mistakes; }
};
using imx_bench = controller_bench<imx_model, hw::i2c_imx<ticking_env>>;
using designware_bench = controller_bench<designware_model, hw::i2c_designware<ticking_env>>;

template <std::size_t N> reloco::array<std::byte, N> pattern(unsigned seed) {
  reloco::array<std::byte, N> out{};
  for (std::size_t i = 0; i < N; ++i)
    out[i] = static_cast<std::byte>((seed + i * 37) & 0xFF);
  return out;
}

template <typename Bench> class I2c : public ::testing::Test {
protected:
  const Bench b{};
  hw::i2c_ref i2c() const { return hw::i2c_ref(*b.bus); }
};
using all_benches = ::testing::Types<gpio_bench, imx_bench, designware_bench, ich_bench>;
TYPED_TEST_SUITE(I2c, all_benches, );

TYPED_TEST(I2c, Probes) {
  const auto bus = this->i2c();
  const auto there = bus.probe(0x50), missing = bus.probe(0x33);
  ASSERT_TRUE(there);
  ASSERT_TRUE(missing);
  EXPECT_TRUE(*there);
  EXPECT_FALSE(*missing);
  EXPECT_EQ(error_of(bus.probe(0x80)), error::invalid_argument);
  EXPECT_EQ(this->b.mistakes(), 0u);
}

TYPED_TEST(I2c, ReadsRepliesOfEverySize) {
  for (std::size_t i = 0; i < 256; ++i)
    this->b.chip().memory[i] = static_cast<std::uint8_t>(i * 3 + 1);
  const auto bus = this->i2c();
  for (std::size_t n = 1; n <= 32; ++n) {
    const reloco::array<std::byte, 1> at{static_cast<std::byte>(n)};
    reloco::array<std::byte, 33> got{};
    ASSERT_TRUE(bus.write_read(0x50, at, got.as_span().first(n))) << n;
    for (std::size_t i = 0; i < n; ++i)
      ASSERT_EQ(std::to_integer<unsigned>(got[i]), ((n + i) * 3 + 1) & 0xFF) << n << " " << i;
    EXPECT_EQ(got[n], std::byte{0});
  }
  reloco::array<std::byte, 1> next{}; // goes on where it was
  ASSERT_TRUE(bus.write_read(0x50, {}, next));
  EXPECT_EQ(std::to_integer<unsigned>(next[0]), (64u * 3 + 1) & 0xFF);
  EXPECT_EQ(this->b.mistakes(), 0u);
}

TYPED_TEST(I2c, ReportsAMissingDevice) {
  const auto bus = this->i2c();
  const reloco::array<std::byte, 2> some{};
  reloco::array<std::byte, 4> got{};
  EXPECT_EQ(error_of(bus.write(0x20, some)), error::not_found);
  EXPECT_EQ(error_of(bus.write_read(0x20, some.as_span().first(1), got)), error::not_found);
  // and works after that
  EXPECT_TRUE(bus.write_read(0x50, some.as_span().first(1), got));
  EXPECT_EQ(this->b.mistakes(), 0u);
}

TYPED_TEST(I2c, ReportsARefusedByte) {
  this->b.chip().broken = true;
  const reloco::array<std::byte, 2> some{};
  const error e = error_of(this->i2c().write(0x50, some));
  // The SMBus controller does not tell which byte it was.
  EXPECT_EQ(e, (std::is_same_v<TypeParam, ich_bench> ? error::not_found : error::io_error));
  EXPECT_EQ(this->b.mistakes(), 0u);
}

TYPED_TEST(I2c, WritesAnEeprom) {
  hw::i2c_eeprom_options opts;
  opts.size = 512;
  opts.page = 16;
  const hw::i2c_eeprom<ticking_env> rom(this->i2c(), 0x50, this->b.env, opts);
  const auto data = pattern<100>(9);
  ASSERT_TRUE(rom.write(205, data)); // from the middle of a page, into the second 256 bytes
  for (std::size_t i = 0; i < data.size(); ++i)
    ASSERT_EQ(this->b.chip().memory[205 + i], std::to_integer<unsigned>(data[i])) << i;
  EXPECT_EQ(this->b.chip().memory[204], 0);
  EXPECT_EQ(this->b.chip().memory[305], 0);
  reloco::array<std::byte, 100> got{};
  ASSERT_TRUE(rom.read(205, got));
  EXPECT_EQ(got, data);
  EXPECT_EQ(error_of(rom.read(413, got)), error::out_of_bounds);
  EXPECT_EQ(error_of(rom.write(513, {})), error::out_of_bounds);
  EXPECT_EQ(this->b.mistakes(), 0u);
}

TYPED_TEST(I2c, WritesALargeEeprom) {
  this->b.chip().wide = true;
  this->b.chip().page = 32;
  hw::i2c_eeprom_options opts;
  opts.size = 1024;
  opts.page = 32;
  opts.address_bytes = 2;
  const hw::i2c_eeprom<ticking_env> rom(this->i2c(), 0x50, this->b.env, opts);
  const auto data = pattern<300>(1);
  const auto wrote = rom.write(250, data);
  if (std::is_same_v<TypeParam, ich_bench>) { // two bytes are more than an SMBus command has
    EXPECT_EQ(error_of(wrote), error::unsupported_operation);
    return;
  }
  ASSERT_TRUE(wrote);
  reloco::array<std::byte, 300> got{};
  ASSERT_TRUE(rom.read(250, got));
  EXPECT_EQ(got, data);
  EXPECT_EQ(this->b.mistakes(), 0u);
}

TYPED_TEST(I2c, TimesOutOnAChipThatStaysBusy) {
  hw::i2c_eeprom_options opts;
  opts.page = 16;
  const hw::i2c_eeprom<ticking_env> rom(this->i2c(), 0x50, this->b.env, opts);
  const auto data = pattern<1>(1);
  ASSERT_TRUE(rom.write(0, data));
  this->b.chip().busy = 1'000'000;
  EXPECT_EQ(error_of(rom.write(0, data)), error::not_found);
}

TEST(I2cRef, CopiesReferToTheBus) {
  const gpio_bench b;
  hw::i2c_ref copy;
  {
    hw::i2c_ref first(*b.bus);
    copy = hw::i2c_ref(first);
  }
  EXPECT_TRUE(copy.write(0x50, {}));
}

TEST(I2cRef, UnboundOneFails) {
  const hw::i2c_ref none;
  EXPECT_FALSE(none);
  EXPECT_EQ(error_of(none.write(1, {})), error::unsupported_operation);
  EXPECT_EQ(none.max_reply(), 0u);
}

TEST(I2cGpio, WaitsForAStretchedClock) {
  const gpio_bench b;
  b.lines->stretch = 7;
  const auto data = pattern<4>(3);
  const hw::i2c_eeprom<ticking_env> rom(hw::i2c_ref(*b.bus), 0x50, b.env);
  ASSERT_TRUE(rom.write(8, data));
  reloco::array<std::byte, 4> got{};
  ASSERT_TRUE(rom.read(8, got));
  EXPECT_EQ(got, data);
  b.lines->stretch = 1000;
  EXPECT_EQ(error_of(rom.read(8, got)), error::timed_out);
}

TEST(I2cGpio, FreesTheBus) {
  const gpio_bench b;
  b.lines->held = 6;
  EXPECT_TRUE(hw::i2c_ref(*b.bus).write(0x50, {}));
  b.lines->held = 100;
  EXPECT_EQ(error_of(hw::i2c_ref(*b.bus).write(0x50, {})), error::io_error);
}

TEST(I2cImx, FindsTheDivider) {
  EXPECT_EQ(hw::i2c_imx_divider(66'000'000, 100'000), 0x39); // 768
  EXPECT_EQ(hw::i2c_imx_divider(66'000'000, 400'000), 0x31); // 192
  EXPECT_EQ(hw::i2c_imx_divider(2'200'000, 100'000), 0x20);  // exactly 22
  EXPECT_EQ(hw::i2c_imx_divider(400'000'000, 10'000), 0x1F); // the slowest
}

TEST(I2cImx, ReportsAnotherMaster) {
  const imx_bench b;
  b.regs->model.lose = true;
  EXPECT_EQ(error_of(hw::i2c_ref(*b.bus).write(0x50, {})), error::busy);
}

TEST(I2cDesignware, SetsTheSpeed) {
  const designware_bench b;
  ASSERT_TRUE(hw::i2c_ref(*b.bus).probe(0x50));
  const designware_model &m = b.regs->model;
  EXPECT_EQ(m.con, 0x63u);
  EXPECT_GE(m.counts[0] + m.counts[1], 1000u); // 100 kHz of 100 MHz
  hw::i2c_designware_options opts;
  opts.bus_hz = 400'000;
  hw::i2c_designware<ticking_env> fast(io_space_ref<device_io_space>(*b.regs), b.env, opts);
  ASSERT_TRUE(hw::i2c_ref(fast).probe(0x50));
  EXPECT_EQ(b.regs->model.con, 0x65u);
  EXPECT_GE(b.regs->model.counts[3] * 10, 13u * 10); // low for 1.3 us
}

TEST(SmbusIch, TellsWhatItCannotDo) {
  const ich_bench b;
  const hw::i2c_ref bus(*b.bus);
  const reloco::array<std::byte, 4> some{};
  reloco::array<std::byte, 40> got{};
  EXPECT_EQ(error_of(bus.write(0x50, some)), error::unsupported_operation);
  EXPECT_EQ(error_of(bus.write_read(0x50, some.as_span().first(1), got)), error::unsupported_operation);
  EXPECT_EQ(error_of(bus.write_read(0x50, some.as_span().first(2), got.as_span().first(1))),
            error::unsupported_operation);
  EXPECT_TRUE(bus.probe(0x50)); // the semaphore was returned
  b.regs->model.status = 0x40;  // the firmware has it
  EXPECT_EQ(error_of(bus.probe(0x50)), error::timed_out);
}

} // namespace
