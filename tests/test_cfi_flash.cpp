// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/hw/cfi_flash.hpp>
#include <structo/io_space_ref.hpp>

#include <reloco/array.hpp>
#include <reloco/bit_ops.hpp>
#include <reloco/cell.hpp>
#include <reloco/flash_store.hpp>

#include <cstdint>

using namespace structo;
using reloco::error;

namespace {

template <typename T> error error_of(const reloco::result<T> &r) { return r ? error{} : r.error(); }

struct shape {
  bool intel = true;
  unsigned bus = 4;     // bytes
  unsigned chip = 2;    // bytes
  unsigned buffer = 32; // bytes in each chip; 0 for none
  bool boot = false;    // four small sectors first
};

/** One chip. Addresses are in its words. */
struct nor_chip {
  static constexpr std::size_t size = 8192;
  static constexpr std::size_t sector = 1024;
  enum class state : std::uint8_t {
    idle,
    program,
    erase,
    count,
    fill,
    confirm,
    lock,
    unlock1,
    unlock2,
    erase1,
    erase2
  };

  shape is;
  reloco::array<std::uint8_t, size> memory{};
  reloco::array<bool, size / 256> locked{};
  state now = state::idle;
  bool query = false;
  bool status = false; // reads give it
  std::uint32_t errors = 0;
  unsigned busy = 0;
  bool erasing = false; // the second half of AMD's erase command
  std::size_t left = 0;
  std::size_t buffer_at = 0;
  std::uint32_t wanted = 0; // of the last word
  bool toggle = false;
  bool broken = false; // programs and erases nothing
  bool stuck = false;  // never ready
  unsigned mistakes = 0;

  std::size_t sector_at(std::size_t byte) const {
    return is.boot && byte < sector ? byte / 256 * 256 : byte / sector * sector;
  }
  std::size_t sector_size(std::size_t byte) const { return is.boot && byte < sector ? 256 : sector; }

  std::uint32_t description(std::size_t n) const {
    unsigned log2 = 0;
    while ((1u << log2) < is.buffer)
      ++log2;
    switch (n) {
    case 0x10:
      return 'Q';
    case 0x11:
      return 'R';
    case 0x12:
      return 'Y';
    case 0x13:
      return is.intel ? 1 : 2;
    case 0x20:
      return is.buffer != 0 ? 6 : 0;
    case 0x2A:
      return log2;
    case 0x2C:
      return is.boot ? 2 : 1;
    case 0x2D:
      return is.boot ? 3 : 7;
    case 0x2F:
      return is.boot ? 1 : 4;
    case 0x31:
      return is.boot ? 6 : 0;
    case 0x33:
      return is.boot ? 4 : 0;
    default:
      return 0;
    }
  }

  std::uint32_t data(std::size_t word) const {
    std::uint32_t v = 0;
    for (unsigned i = is.chip; i-- != 0;)
      v = (v << 8) | memory[word * is.chip + i];
    return v;
  }
  std::uint32_t read(std::size_t word) {
    if (query)
      return description(word);
    if (is.intel) {
      if (!status)
        return data(word);
      if (busy != 0 || stuck) {
        busy -= busy != 0 ? 1 : 0;
        return 0;
      }
      return 0x80 | errors;
    }
    if (busy != 0 || stuck || errors != 0) {
      busy -= busy != 0 ? 1 : 0;
      toggle = !toggle;
      return (((erasing ? 0xFF : wanted) ^ 0x80) & 0x80) | (toggle ? 0x40u : 0u) |
             (busy == 0 && errors != 0 ? 0x20u : 0u);
    }
    return data(word);
  }

  void burn(std::size_t word, std::uint32_t v) {
    if (is.intel && locked[word * is.chip / 256]) {
      errors = 0x12;
      return;
    }
    if (broken) {
      errors = is.intel ? 0x10 : 0x20;
      return;
    }
    for (unsigned i = 0; i < is.chip; ++i, v >>= 8) {
      std::uint8_t &byte = memory[word * is.chip + i];
      mistakes += (~std::uint32_t{byte} & v & 0xFF) != 0 ? 1 : 0;
      byte = static_cast<std::uint8_t>(byte & v);
    }
  }
  void wipe(std::size_t word) {
    const std::size_t from = sector_at(word * is.chip);
    if (is.intel && locked[from / 256]) {
      errors = 0x22;
      return;
    }
    if (broken) {
      errors = 0x20;
      return;
    }
    for (std::size_t i = 0; i < sector_size(from); ++i)
      memory[from + i] = 0xFF;
  }

  void write(std::size_t word, std::uint32_t v) {
    mistakes += busy != 0 ? 1 : 0;
    if (is.intel)
      intel_write(word, v);
    else
      amd_write(word, v);
  }
  void intel_write(std::size_t word, std::uint32_t v) {
    const std::uint32_t c = v & 0xFF;
    const state was = now;
    now = state::idle;
    switch (was) {
    case state::program:
      burn(word, v);
      busy = 2;
      return;
    case state::erase:
      if (c == 0xD0) {
        wipe(word);
        busy = 3;
      } else {
        errors |= 0x30;
      }
      return;
    case state::count:
      left = c + 1;
      buffer_at = word / (is.buffer / is.chip);
      mistakes += left > is.buffer / is.chip ? 1 : 0;
      now = state::fill;
      return;
    case state::fill:
      mistakes += word / (is.buffer / is.chip) != buffer_at ? 1 : 0;
      burn(word, v);
      now = --left == 0 ? state::confirm : state::fill;
      return;
    case state::confirm:
      busy = 2;
      errors |= c == 0xD0 ? 0 : 0x30;
      return;
    case state::lock:
      if (c == 0xD0)
        for (std::size_t i = 0; i < sector_size(word * is.chip); i += 256)
          locked[(sector_at(word * is.chip) + i) / 256] = false;
      return;
    default:
      break;
    }
    status = c != 0xFF && c != 0xF0 && c != 0x98;
    query = c == 0x98;
    switch (c) {
    case 0x50:
      errors = 0;
      break;
    case 0x40:
      now = state::program;
      break;
    case 0x20:
      now = state::erase;
      break;
    case 0xE8:
      mistakes += is.buffer == 0 ? 1 : 0;
      now = state::count;
      break;
    case 0x60:
      now = state::lock;
      break;
    default:
      break;
    }
  }
  void amd_write(std::size_t word, std::uint32_t v) {
    const std::uint32_t c = v & 0xFF;
    const state was = now;
    now = state::idle;
    switch (was) {
    case state::program:
      burn(word, v);
      wanted = v;
      erasing = false;
      busy = 2;
      return;
    case state::count:
      left = c + 1;
      now = state::fill;
      return;
    case state::fill:
      burn(word, v);
      wanted = v;
      erasing = false;
      now = --left == 0 ? state::confirm : state::fill;
      return;
    case state::confirm:
      mistakes += c != 0x29 ? 1 : 0;
      busy = 2;
      return;
    case state::unlock1:
      mistakes += word != 0x2AA || c != 0x55 ? 1 : 0;
      now = state::unlock2;
      return;
    case state::unlock2:
      if (left == ~std::size_t{0}) { // after 0x80
        left = 0;
        mistakes += c != 0x30 ? 1 : 0;
        wipe(word);
        erasing = true;
        busy = 3;
        return;
      }
      if (c == 0xA0)
        now = state::program;
      else if (c == 0x25)
        now = state::count;
      else if (c == 0x80)
        left = ~std::size_t{0};
      else if (c == 0xF0)
        errors = 0;
      else
        ++mistakes;
      return;
    default:
      break;
    }
    if (c == 0xAA && word == 0x555)
      now = state::unlock1;
    else if (c == 0x98 && word == 0x55)
      query = true;
    else if (c == 0xF0)
      query = false;
  }
};

/** Chips side by side. */
struct nor_bus {
  shape is;
  reloco::array<nor_chip, 4> chips{};

  explicit nor_bus(const shape &s) : is(s) {
    for (nor_chip &c : chips)
      c.is = s;
  }
  std::uint32_t read(std::uint64_t at) {
    std::uint32_t v = 0;
    for (unsigned lane = 0; lane < is.bus; lane += is.chip) {
      const std::uint32_t mask = reloco::low_bits<std::uint32_t>(8 * is.chip);
      v |= (chips[lane / is.chip].read(static_cast<std::size_t>(at / is.bus)) & mask) << (8 * lane);
    }
    return v;
  }
  void write(std::uint64_t at, std::uint32_t v) {
    for (unsigned lane = 0; lane < is.bus; lane += is.chip)
      chips[lane / is.chip].write(static_cast<std::size_t>(at / is.bus), v >> (8 * lane));
  }
  unsigned mistakes() const {
    unsigned n = 0;
    for (const nor_chip &c : chips)
      n += c.mistakes;
    return n;
  }
};
using shared_bus = test_cell<nor_bus>;

struct test_env {
  reloco::cell<std::uint64_t> time{0};
  std::uint64_t now_ms() const noexcept {
    time.set(time.get() + 1);
    return time.get();
  }
  void relax() const noexcept {}
};

} // namespace

template <> struct structo::io_space_traits<nor_bus> {
  using bus = nor_bus;
  static reloco::result<std::uint8_t> read8(bus &b, std::uint64_t a) noexcept {
    return static_cast<std::uint8_t>(b.read(a));
  }
  static reloco::result<std::uint16_t> read16(bus &b, std::uint64_t a) noexcept {
    return static_cast<std::uint16_t>(b.read(a));
  }
  static reloco::result<std::uint32_t> read32(bus &b, std::uint64_t a) noexcept { return b.read(a); }
  static reloco::result<std::uint64_t> read64(bus &, std::uint64_t) noexcept {
    return reloco::unexpected(error::unsupported_operation);
  }
  static reloco::result<void> write8(bus &b, std::uint64_t a, std::uint8_t v) noexcept {
    b.write(a, v);
    return {};
  }
  static reloco::result<void> write16(bus &b, std::uint64_t a, std::uint16_t v) noexcept {
    b.write(a, v);
    return {};
  }
  static reloco::result<void> write32(bus &b, std::uint64_t a, std::uint32_t v) noexcept {
    b.write(a, v);
    return {};
  }
  static reloco::result<void> write64(bus &, std::uint64_t, std::uint64_t) noexcept {
    return reloco::unexpected(error::unsupported_operation);
  }
};

namespace {

using flash = hw::cfi_flash<test_env>;

/** The bytes of a test pattern. */
template <std::size_t N> reloco::array<std::byte, N> pattern(unsigned seed) {
  reloco::array<std::byte, N> out{};
  for (std::size_t i = 0; i < N; ++i)
    out[i] = static_cast<std::byte>((seed + i * 37) & 0xFF);
  return out;
}

class CfiFlash : public ::testing::TestWithParam<shape> {
protected:
  const shared_bus bus{GetParam()};
  const test_env env{};
};

TEST_P(CfiFlash, FindsTheChips) {
  const shape s = GetParam();
  const auto f = flash::try_probe(io_space_ref<device_io_space>(*bus), s.bus, env);
  ASSERT_TRUE(f);
  EXPECT_EQ(f->chips(), s.bus / s.chip);
  EXPECT_EQ(f->geometry().sector_size, 1024 * (s.bus / s.chip));
  EXPECT_EQ(f->geometry().sector_count, s.boot ? 7u : 8u);
  EXPECT_EQ(f->geometry().program_size, s.bus);
  EXPECT_EQ(f->offset(), s.boot ? 1024 * (s.bus / s.chip) : 0u);
  EXPECT_EQ(bus->mistakes(), 0u);
}

TEST_P(CfiFlash, ErasesProgramsAndReads) {
  const shape s = GetParam();
  auto f = flash::try_probe(io_space_ref<device_io_space>(*bus), s.bus, env);
  ASSERT_TRUE(f);
  const std::size_t sector = f->geometry().sector_size;
  ASSERT_TRUE(f->erase(1));
  reloco::array<std::byte, 300> got{};
  ASSERT_TRUE(f->read(sector - 1, got));
  EXPECT_EQ(got[0], std::byte{0});
  for (std::size_t i = 1; i < got.size(); ++i)
    ASSERT_EQ(got[i], std::byte{0xFF}) << i;

  const auto data = pattern<200>(5);
  ASSERT_TRUE(f->program(sector + 28, data.as_span())); // over several buffers, from the middle of one
  ASSERT_TRUE(f->read(sector + 25, got));
  EXPECT_EQ(got[2], std::byte{0xFF});
  for (std::size_t i = 0; i < data.size(); ++i)
    ASSERT_EQ(got[3 + i], data[i]) << i;
  EXPECT_EQ(got[203], std::byte{0xFF});
  EXPECT_EQ(bus->mistakes(), 0u);
}

TEST_P(CfiFlash, RefusesWhatIsOutside) {
  const shape s = GetParam();
  auto f = flash::try_probe(io_space_ref<device_io_space>(*bus), s.bus, env);
  ASSERT_TRUE(f);
  const std::size_t all = f->geometry().sector_size * f->geometry().sector_count;
  reloco::array<std::byte, 8> some{};
  EXPECT_TRUE(f->read(all - 8, some));
  EXPECT_EQ(error_of(f->read(all - 7, some)), error::out_of_bounds);
  EXPECT_EQ(error_of(f->program(all, some.as_span())), error::out_of_bounds);
  EXPECT_EQ(error_of(f->erase(f->geometry().sector_count)), error::out_of_bounds);
  if (s.bus != 1) {
    EXPECT_EQ(error_of(f->program(1, some.as_span())), error::invalid_argument);
  }
}

TEST_P(CfiFlash, TellsWhatWentWrong) {
  const shape s = GetParam();
  auto f = flash::try_probe(io_space_ref<device_io_space>(*bus), s.bus, env);
  ASSERT_TRUE(f);
  ASSERT_TRUE(f->erase(1));
  const auto data = pattern<32>(1);
  const std::size_t at = f->geometry().sector_size;
  nor_chip &last = bus->chips[f->chips() - 1];
  last.broken = true; // one chip alone
  EXPECT_EQ(error_of(f->program(at, data.as_span())), error::io_error);
  last.broken = false;
  last.stuck = true;
  EXPECT_EQ(error_of(f->program(at + 512, data.as_span())), error::timed_out);
  last.stuck = false;
  for (nor_chip &c : bus->chips) // a reset
    c.now = nor_chip::state::idle;
  ASSERT_TRUE(f->erase(1)); // works again
  ASSERT_TRUE(f->program(at, data.as_span()));
  reloco::array<std::byte, 32> got{};
  ASSERT_TRUE(f->read(at, got));
  EXPECT_EQ(got, data);
  last.broken = true;
  EXPECT_EQ(error_of(f->erase(2)), error::io_error);
}

TEST_P(CfiFlash, HoldsSettings) {
  auto f = flash::try_probe(io_space_ref<device_io_space>(*bus), GetParam().bus, env);
  ASSERT_TRUE(f);
  auto store = reloco::flash_store<flash>::open(*f);
  ASSERT_TRUE(store);
  for (unsigned i = 0; i < 200; ++i) {
    const auto value = pattern<60>(i);
    ASSERT_TRUE(store->put("name", value.as_span())) << i;
  }
  reloco::array<std::byte, 60> got{};
  const auto size = store->get("name", got);
  ASSERT_TRUE(size);
  EXPECT_EQ(got, pattern<60>(199));
  EXPECT_EQ(bus->mistakes(), 0u);
}

INSTANTIATE_TEST_SUITE_P(Chips, CfiFlash,
                         ::testing::Values(shape{true, 4, 2, 32, false}, shape{true, 4, 4, 64, false},
                                           shape{true, 2, 2, 0, false}, shape{true, 1, 1, 32, true},
                                           shape{true, 4, 1, 8, false}, shape{false, 4, 2, 32, false},
                                           shape{false, 2, 2, 0, true}, shape{false, 2, 1, 64, false},
                                           shape{false, 1, 1, 0, false}));

TEST(CfiFlashChips, UnlocksIntelBlocks) {
  const shared_bus bus{shape{}};
  const test_env env;
  auto f = flash::try_probe(io_space_ref<device_io_space>(*bus), 4, env);
  ASSERT_TRUE(f);
  for (nor_chip &c : bus->chips)
    c.locked.fill(true);
  ASSERT_TRUE(f->erase(2));
  for (nor_chip &c : bus->chips)
    c.locked.fill(true);
  const auto data = pattern<64>(9);
  ASSERT_TRUE(f->program(2 * 2048, data.as_span()));
  reloco::array<std::byte, 64> got{};
  ASSERT_TRUE(f->read(2 * 2048, got));
  EXPECT_EQ(got, data);
  EXPECT_TRUE(bus->chips[0].locked[0]); // only that one
  EXPECT_FALSE(bus->chips[0].locked[2 * 4]);
}

TEST(CfiFlashChips, FindsNothingWhereNothingIs) {
  const shared_bus bus{shape{}};
  const test_env env;
  EXPECT_EQ(error_of(flash::try_probe(io_space_ref<device_io_space>(*bus), 3, env)), error::invalid_argument);
  const shared_bus other{shape{true, 4, 4, 32, false}};
  other->chips[0].is.chip = 4;
  EXPECT_TRUE(flash::try_probe(io_space_ref<device_io_space>(*other), 4, env));
  EXPECT_EQ(error_of(flash::try_probe(io_space_ref<device_io_space>(*other), 1, env)), error::not_found);
  hw::cfi_flash_options opts;
  opts.program_size = 64;
  EXPECT_EQ(error_of(flash::try_probe(io_space_ref<device_io_space>(*bus), 4, env, opts)), error::invalid_argument);
  opts.program_size = 32;
  const auto f = flash::try_probe(io_space_ref<device_io_space>(*bus), 4, env, opts);
  ASSERT_TRUE(f);
  EXPECT_EQ(f->geometry().program_size, 32u);
}

} // namespace
