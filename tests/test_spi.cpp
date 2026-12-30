// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "register_model.hpp"
#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/hw/spi_cadence.hpp>
#include <structo/hw/spi_designware.hpp>
#include <structo/hw/spi_gpio.hpp>
#include <structo/hw/spi_nor.hpp>
#include <structo/hw/spi_ref.hpp>
#include <structo/hw/spi_sifive.hpp>

#include <reloco/array.hpp>
#include <reloco/flash_store.hpp>

#include <cstdint>
#include <vector>

using namespace structo;
using reloco::error;

namespace {

template <typename T> error error_of(const reloco::result<T> &r) { return r ? error{} : r.error(); }

constexpr std::size_t mib = std::size_t{1} << 20;

struct nor_shape {
  std::size_t size = 1 * mib;
  bool sfdp = true;
  bool own_commands = false; // for 4-byte addresses
  bool map = false;          // sectors of several sizes
  std::uint32_t id = 0x20'BA14;
};

/** A flash chip, byte by byte. */
struct nor_chip {
  nor_shape is{};
  std::vector<std::uint8_t> memory = std::vector<std::uint8_t>(1 * mib, std::uint8_t{0});
  std::vector<std::uint8_t> description{};

  bool selected = false, enabled = false, four = false, asleep = false;
  std::size_t count = 0, at = 0;
  std::uint8_t code = 0, protection = 0;
  unsigned busy = 0;
  unsigned mistakes = 0, switches = 0;
  unsigned stall = 0; // how long it takes after the four bytes of command 0x83, as TPMs do
  std::vector<std::uint8_t> written{};

  void word(std::uint32_t v) {
    for (int i = 0; i < 4; ++i, v >>= 8)
      description.push_back(static_cast<std::uint8_t>(v));
  }
  void become(const nor_shape &s) {
    is = s;
    memory.assign(s.size, std::uint8_t{0});
    description.clear();
    if (!s.sfdp)
      return;
    word(0x5044'4653);
    word(0xFF02'0106);
    word(0x1001'0600); // the basic table: 16 words, at 0x40
    word(0xFF00'0040);
    word(0x0201'0084); // 4-byte commands, at 0x80
    word(0xFF00'0080);
    word(0x0201'0081); // the sector map, or something unknown
    word(s.map ? 0xFF00'0090 : 0x0100'0090);
    description.resize(0x40, 0xFF);
    word(s.size > 16 * mib ? 0xFFF3'20E5 : 0xFFF1'20E5);
    word(static_cast<std::uint32_t>(s.size * 8 - 1));
    for (int i = 2; i < 7; ++i)
      word(0);
    word(0x520F'200C); // 4 KiB with 0x20, 32 KiB with 0x52
    word(0x0000'D810); // 64 KiB with 0xD8
    word(0);
    word(0x82); // pages of 256
    for (int i = 11; i < 16; ++i)
      word(0);
    word(s.own_commands ? 0x0000'0A41 : 0); // read, program, erase types 1 and 3
    word(0xFFDC'5C21);
  }

  void select(bool on) {
    if (selected && !on)
      finish();
    selected = on;
    count = at = 0;
  }
  std::size_t address_bytes() const {
    if (code == 0x5A)
      return 3;
    return four || code == 0x13 || code == 0x12 || code == 0x21 || code == 0xDC ? 4 : 3;
  }
  bool has_address() const {
    switch (code) {
    case 0x03:
    case 0x13:
    case 0x02:
    case 0x12:
    case 0x20:
    case 0x21:
    case 0x52:
    case 0xD8:
    case 0xDC:
    case 0x5A:
      return true;
    default:
      return false;
    }
  }
  std::uint8_t exchange(std::uint8_t v) {
    if (!selected)
      return 0xFF;
    const std::size_t i = count++;
    if (i == 0) {
      code = v;
      if (asleep && code != 0xAB)
        code = 0;
      if (busy != 0 && code != 0x05)
        code = 0;
      return 0xFF;
    }
    if (code == 0x83) {
      if (i < 3)
        return 0;
      if (i == 3)
        at = 0;
      if (at == 0) { // 1 once it is ready
        at = stall == 0 ? 1 : 0;
        stall -= stall != 0 ? 1 : 0;
        return static_cast<std::uint8_t>(at);
      }
      written.push_back(v);
      return static_cast<std::uint8_t>(0x40 + at++);
    }
    if (has_address() && i <= address_bytes()) {
      at = at << 8 | v;
      return 0xFF;
    }
    const std::size_t data = has_address() ? i - 1 - address_bytes() : i - 1;
    switch (code) {
    case 0x05:
      busy -= busy != 0 ? 1 : 0;
      return static_cast<std::uint8_t>(protection | (enabled ? 2 : 0) | (busy != 0 ? 1 : 0));
    case 0x9F:
      return data < 3 ? static_cast<std::uint8_t>(is.id >> (16 - 8 * data)) : std::uint8_t{0};
    case 0x5A:
      return data == 0 || at + data - 1 >= description.size() ? std::uint8_t{0xFF} : description.at(at + data - 1);
    case 0x03:
    case 0x13:
      return memory.at((at + data) % is.size);
    case 0x02:
    case 0x12:
      if (enabled && (protection & 0x3C) == 0) { // goes round within the page
        std::uint8_t &to = memory.at(((at & ~std::size_t{0xFF}) | ((at + data) & 0xFF)) % is.size);
        mistakes += (~unsigned{to} & v) != 0 ? 1 : 0;
        to = static_cast<std::uint8_t>(to & v);
      }
      return 0xFF;
    case 0x01:
      if (enabled)
        protection = v & 0xFC;
      return 0xFF;
    default:
      return 0xFF;
    }
  }
  void finish() {
    std::size_t erased = 0;
    switch (code) {
    case 0x06:
      enabled = true;
      return;
    case 0x04:
      enabled = false;
      return;
    case 0xAB:
      asleep = false;
      return;
    case 0xB7:
    case 0xE9:
      mistakes += enabled ? 0 : 1; // as this one wants it
      four = code == 0xB7;
      ++switches;
      return;
    case 0x20:
    case 0x21:
      erased = 0x1000;
      break;
    case 0x52:
      erased = 0x8000;
      break;
    case 0xD8:
    case 0xDC:
      erased = 0x1'0000;
      break;
    case 0x02:
    case 0x12:
    case 0x01:
      break;
    default:
      return;
    }
    mistakes += enabled ? 0 : 1;
    if (erased != 0 && (protection & 0x3C) == 0)
      for (std::size_t i = 0; i < erased; ++i)
        memory.at((at / erased * erased + i) % is.size) = 0xFF;
    enabled = false;
    busy = 3;
  }
};

/** What a shift register at the other end returns: what came in one byte before. Checks the edges of each mode. */
struct echo_pins {
  unsigned mode = 0;
  bool clock = false, out = false, in = false;
  unsigned previous = 0xA5, shift = 0, bits = 0, mistakes = 0;
  bool selected = false;

  bool idle() const { return (mode & 2) != 0; }
  void select(unsigned, bool on) {
    mistakes += clock != idle() ? 1 : 0;
    selected = on;
    bits = 0;
    if (on && (mode & 1) == 0)
      in = (previous & 0x80) != 0;
  }
  void mosi(bool high) { out = high; }
  bool miso() { return in; }
  void delay() {}
  void sck(bool high) {
    if (high == clock)
      return;
    clock = high;
    if (!selected)
      return;
    const bool leading = high != idle(), samples = leading == ((mode & 1) == 0);
    if (samples) {
      shift = (shift << 1 | (out ? 1u : 0u)) & 0xFF;
      if (++bits == 8) {
        previous = shift;
        bits = 0;
      }
    } else {
      in = (previous >> (7 - bits) & 1) != 0;
    }
  }
};

struct byte_queue {
  reloco::array<std::uint8_t, 256> bytes{};
  std::size_t first = 0, count = 0;
  bool empty() const { return count == 0; }
  std::size_t size() const { return count; }
  void clear() { count = 0; }
  void push(std::uint8_t v) { bytes[(first + count++) % 256] = v; }
  std::uint8_t pop() {
    const std::uint8_t v = bytes[first];
    first = (first + 1) % 256;
    --count;
    return v;
  }
};

struct cadence_model {
  using word = std::uint32_t;
  nor_chip chip{};
  byte_queue in{};
  std::uint32_t control = 0, on = 0;
  unsigned mistakes = 0;

  std::uint32_t read(std::uint64_t a) {
    if (a == 0x04)
      return in.empty() ? 4u : 0x14u;
    if (a == 0x20) {
      mistakes += in.empty() ? 1 : 0;
      return in.empty() ? 0u : in.pop();
    }
    return a == 0x00 ? control : 0;
  }
  void write(std::uint64_t a, std::uint32_t v) {
    if (a == 0x00) {
      control = v;
      mistakes += (v & 0x4001) != 0x4001 ? 1 : 0;
      chip.select(on != 0 && (v >> 10 & 0xF) == 0xD);
    } else if (a == 0x14) {
      on = v & 1;
    } else if (a == 0x1C) {
      mistakes += on == 0 || in.size() >= 128 ? 1 : 0;
      in.push(chip.exchange(static_cast<std::uint8_t>(v)));
    }
  }
};

struct sifive_model {
  using word = std::uint32_t;
  nor_chip chip{};
  byte_queue in{};
  std::uint32_t which = 0, divider = 0, format = 0, mapped = 1;
  unsigned mistakes = 0;

  std::uint32_t read(std::uint64_t a) {
    if (a == 0x4C)
      return in.empty() ? 1u << 31 : in.pop();
    return 0;
  }
  void write(std::uint64_t a, std::uint32_t v) {
    switch (a) {
    case 0x00:
      divider = v;
      break;
    case 0x10:
      which = v;
      break;
    case 0x18:
      chip.select(v == 2 && which == 1);
      break;
    case 0x40:
      format = v;
      break;
    case 0x48:
      mistakes += in.size() >= 8 || format != 0x8'0000 || mapped != 0 ? 1 : 0;
      in.push(chip.exchange(static_cast<std::uint8_t>(v)));
      break;
    case 0x60:
      mapped = v & 1;
      break;
    default:
      break;
    }
  }
};

template <bool Wide> struct designware_model {
  using word = std::uint32_t;
  static constexpr std::size_t depth = 32;
  nor_chip chip{};
  byte_queue in{}, out{};
  std::uint32_t control = 0, on = 0, chips = 0, threshold = 0, divider = 0;
  unsigned mistakes = 0;

  std::uint32_t read(std::uint64_t a) {
    switch (a) {
    case 0x00:
      return control;
    case 0x18:
      return threshold;
    case 0x28:
      return (in.empty() ? 0u : 8u) | (out.empty() ? 4u : 0u) | 2u;
    case 0x60:
      mistakes += in.empty() ? 1 : 0;
      return in.empty() ? 0u : in.pop();
    default:
      return 0;
    }
  }
  void write(std::uint64_t a, std::uint32_t v) {
    switch (a) {
    case 0x00:
      mistakes += on != 0 ? 1 : 0;
      control = Wide ? v & 0x001F'FFF0 : v & 0xFFFF;
      break;
    case 0x08:
      on = v & 1;
      if (on == 0) {
        in.clear();
        out.clear();
      }
      break;
    case 0x10:
      chips = v;
      run();
      break;
    case 0x14:
      mistakes += on != 0 ? 1 : 0;
      divider = v;
      break;
    case 0x18:
      if (v < depth)
        threshold = v;
      break;
    case 0x60:
      mistakes += on == 0 || out.size() >= depth ? 1 : 0;
      out.push(static_cast<std::uint8_t>(v));
      run();
      break;
    default:
      break;
    }
  }
  void run() {
    if (on == 0 || chips == 0)
      return;
    const std::uint32_t frame = Wide ? control >> 16 & 0x1F : control & 0xF;
    mistakes += frame != 7 || chips != 2 ? 1 : 0;
    while (!out.empty()) {
      in.push(chip.exchange(out.pop()));
      mistakes += in.size() > depth ? 1 : 0;
    }
  }
};

template <typename Model, typename Controller> struct controller_bench {
  controller_bench() = default;
  controller_bench(const controller_bench &) = delete;
  controller_bench &operator=(const controller_bench &) = delete;
  test_cell<register_model<Model>> regs{};
  ticking_env env{};
  test_cell<Controller> controller{io_space_ref<device_io_space>(*regs), env};
  test_cell<hw::spi_device<Controller>> device{*controller, hw::spi_config{1, 0, 10'000'000}};
  nor_chip &chip() const { return regs->model.chip; }
  unsigned mistakes() const { return regs->mistakes + regs->model.mistakes + regs->model.chip.mistakes; }
};
/** Its environment has the chip select. */
template <bool Wide> struct designware_bench {
  designware_bench() = default;
  designware_bench(const designware_bench &) = delete;
  designware_bench &operator=(const designware_bench &) = delete;
  using model = designware_model<Wide>;
  struct RELOCO_POINTER selecting_env : ticking_env {
    const test_cell<register_model<model>> &regs;
    explicit selecting_env(const test_cell<register_model<model>> &r RELOCO_LIFETIMEBOUND) : regs(r) {}
    void chip_select(unsigned which, bool on) const noexcept { regs->model.chip.select(on && which == 1); }
  };
  using controller_type = hw::spi_designware<selecting_env>;
  test_cell<register_model<model>> regs{};
  selecting_env env{regs};
  test_cell<controller_type> controller{io_space_ref<device_io_space>(*regs), env};
  test_cell<hw::spi_device<controller_type>> device{*controller, hw::spi_config{1, 0, 10'000'000}};
  nor_chip &chip() const { return regs->model.chip; }
  unsigned mistakes() const { return regs->mistakes + regs->model.mistakes + regs->model.chip.mistakes; }
};
using cadence_bench = controller_bench<cadence_model, hw::spi_cadence<ticking_env>>;
using sifive_bench = controller_bench<sifive_model, hw::spi_sifive<ticking_env>>;

template <std::size_t N> reloco::array<std::byte, N> pattern(unsigned seed) {
  reloco::array<std::byte, N> out{};
  for (std::size_t i = 0; i < N; ++i)
    out[i] = static_cast<std::byte>((seed + i * 37) & 0xFF);
  return out;
}

template <typename Bench> class SpiNor : public ::testing::Test {
protected:
  using flash = hw::spi_nor<ticking_env>;
  const Bench b{};
  const ticking_env clock{};
  auto probe(const nor_shape &s, const hw::spi_nor_options &opts = {}) const {
    b.chip().become(s);
    return flash::try_probe(hw::spi_ref(*b.device), clock, opts);
  }
};
using all_benches = ::testing::Types<cadence_bench, sifive_bench, designware_bench<false>, designware_bench<true>>;
TYPED_TEST_SUITE(SpiNor, all_benches, );

TYPED_TEST(SpiNor, ReadsWhatTheChipTells) {
  const auto f = this->probe({});
  ASSERT_TRUE(f);
  EXPECT_TRUE(f->has_sfdp());
  EXPECT_EQ(f->id(), 0x20'BA14u);
  EXPECT_EQ(f->geometry().sector_size, 0x1000u);
  EXPECT_EQ(f->geometry().sector_count, 256u);
  EXPECT_EQ(f->page_size(), 256u);
  EXPECT_EQ(this->b.mistakes(), 0u);
}

TYPED_TEST(SpiNor, WaitsForTheDevice) {
  const hw::spi_ref spi(*this->b.device);
  const reloco::array<std::byte, 4> command{std::byte{0x83}, std::byte{0xD4}, std::byte{0}, std::byte{0x24}};
  const auto out = pattern<64>(3);
  for (const unsigned stall : {0u, 1u, 9u, 30u}) {
    nor_chip &chip = this->b.chip();
    reloco::array<std::byte, 64> in{};
    hw::spi_transfer t;
    t.command = command;
    t.in = in;
    t.waits = true;
    chip.stall = stall;
    ASSERT_TRUE(spi.transfer(t)) << stall;
    EXPECT_EQ(in[0], std::byte{0x41});
    EXPECT_EQ(in[63], std::byte{0x80});
    t.in = {};
    t.out = out;
    chip.stall = stall;
    chip.written.clear();
    ASSERT_TRUE(spi.transfer(t)) << stall;
    ASSERT_EQ(chip.written.size(), 64u);
    EXPECT_EQ(chip.written.at(63), std::to_integer<unsigned>(out[63]));
  }
  hw::spi_transfer t;
  t.command = command;
  t.waits = true;
  this->b.chip().stall = 1'000'000;
  EXPECT_EQ(error_of(spi.transfer(t)), error::timed_out);
  EXPECT_FALSE(this->b.chip().selected);
  this->b.chip().stall = 0;
  EXPECT_TRUE(spi.transfer(t)); // and the next one is not disturbed
  t.command = {};
  t.out = out;
  EXPECT_EQ(error_of(spi.transfer(t)), error::invalid_argument);
  EXPECT_EQ(this->b.mistakes(), 0u);
}

TYPED_TEST(SpiNor, ErasesProgramsAndReads) {
  auto f = this->probe({});
  ASSERT_TRUE(f);
  ASSERT_TRUE(f->erase(3));
  const auto &memory = this->b.chip().memory;
  EXPECT_EQ(memory.at(0x2FFF), 0);
  EXPECT_EQ(memory.at(0x3000), 0xFF);
  EXPECT_EQ(memory.at(0x3FFF), 0xFF);
  EXPECT_EQ(memory.at(0x4000), 0);
  const auto data = pattern<700>(5);
  ASSERT_TRUE(f->program(0x30C1, data)); // over several pages
  EXPECT_EQ(memory.at(0x30C0), 0xFF);
  EXPECT_EQ(memory.at(0x30C1 + 700), 0xFF);
  reloco::array<std::byte, 700> got{};
  ASSERT_TRUE(f->read(0x30C1, got));
  EXPECT_EQ(got, data);
  EXPECT_EQ(error_of(f->read(1 * mib - 699, got)), error::out_of_bounds);
  EXPECT_EQ(error_of(f->program(1 * mib, data)), error::out_of_bounds);
  EXPECT_EQ(error_of(f->erase(256)), error::out_of_bounds);
  EXPECT_TRUE(f->read(1 * mib, {}));
  EXPECT_EQ(this->b.mistakes(), 0u);
}

TYPED_TEST(SpiNor, ReachesBeyond16MiB) {
  for (const bool own : {true, false}) {
    auto f = this->probe({32 * mib, true, own, false, 0x9D'7019});
    ASSERT_TRUE(f);
    EXPECT_EQ(f->geometry().sector_size, 0x1000u);
    const std::size_t sector = (16 * mib + 0x5000) / 0x1000;
    ASSERT_TRUE(f->erase(sector));
    const auto data = pattern<300>(8);
    ASSERT_TRUE(f->program(16 * mib + 0x5080, data));
    reloco::array<std::byte, 300> got{};
    ASSERT_TRUE(f->read(16 * mib + 0x5080, got));
    EXPECT_EQ(got, data);
    const nor_chip &chip = this->b.chip();
    EXPECT_EQ(chip.memory.at(16 * mib + 0x5080), std::to_integer<unsigned>(data[0]));
    EXPECT_EQ(chip.memory.at(0x5080), 0); // where the address without its first byte is
    EXPECT_EQ(chip.switches == 0, own);
    EXPECT_FALSE(chip.four); // as the boot ROM wants it
  }
  EXPECT_EQ(this->b.mistakes(), 0u);
}

TYPED_TEST(SpiNor, KeepsAFlashStore) {
  hw::spi_nor_options opts;
  opts.program_size = 16;
  const auto value = pattern<90>(2);
  auto f = this->probe({}, opts);
  ASSERT_TRUE(f);
  for (std::size_t i = 0; i < f->geometry().sector_count; ++i)
    ASSERT_TRUE(f->erase(i));
  {
    auto store = reloco::flash_store<hw::spi_nor<ticking_env>>::open(std::move(*f));
    ASSERT_TRUE(store);
    for (int i = 0; i < 100; ++i)
      ASSERT_TRUE(store->put("name", value.as_span().first(static_cast<std::size_t>(i % 90))));
    ASSERT_TRUE(store->put("name", value));
  }
  auto again = hw::spi_nor<ticking_env>::try_probe(hw::spi_ref(*this->b.device), this->clock, opts);
  ASSERT_TRUE(again);
  auto store = reloco::flash_store<hw::spi_nor<ticking_env>>::open(std::move(*again));
  ASSERT_TRUE(store);
  reloco::array<std::byte, 90> got{};
  const auto n = store->get("name", got);
  ASSERT_TRUE(n);
  EXPECT_EQ(got, value);
  EXPECT_EQ(this->b.mistakes(), 0u);
}

using SpiNorChip = SpiNor<sifive_bench>;

TEST_F(SpiNorChip, TakesTheSectorsAskedFor) {
  hw::spi_nor_options opts;
  opts.sector_size = 0x1'0000;
  auto f = probe({}, opts);
  ASSERT_TRUE(f);
  EXPECT_EQ(f->geometry().sector_count, 16u);
  ASSERT_TRUE(f->erase(1));
  EXPECT_EQ(b.chip().memory.at(0xFFFF), 0);
  EXPECT_EQ(b.chip().memory.at(0x1'FFFF), 0xFF);
  EXPECT_EQ(b.chip().memory.at(0x2'0000), 0);
  opts.sector_size = 0x2000;
  EXPECT_EQ(error_of(probe({}, opts)), error::invalid_argument);
  opts = {};
  opts.program_size = 3;
  EXPECT_EQ(error_of(probe({}, opts)), error::invalid_argument);
  // 32 KiB sectors have no command of their own for 4-byte addresses here.
  opts = {};
  opts.sector_size = 0x8000;
  auto large = probe({32 * mib, true, true, false, 0x9D'7019}, opts);
  ASSERT_TRUE(large);
  ASSERT_TRUE(large->erase(1023));
  EXPECT_EQ(b.chip().memory.at(32 * mib - 1), 0xFF);
  EXPECT_EQ(b.chip().memory.at(32 * mib - 0x8001), 0);
  EXPECT_NE(b.chip().switches, 0u);
}

TEST_F(SpiNorChip, GuessesWithoutADescription) {
  auto f = probe({1 * mib, false, false, false, 0x20'BA14});
  ASSERT_TRUE(f);
  EXPECT_FALSE(f->has_sfdp());
  EXPECT_EQ(f->geometry().sector_size, 0x1'0000u);
  EXPECT_EQ(f->geometry().sector_count, 16u);
  // An ID that tells nothing.
  const nor_shape sst{1 * mib, false, false, false, 0xBF'2505};
  EXPECT_EQ(error_of(probe(sst)), error::unsupported_operation);
  hw::spi_nor_options opts;
  opts.size = 1 * mib;
  opts.sector_size = 0x1000;
  auto g = probe(sst, opts);
  ASSERT_TRUE(g);
  ASSERT_TRUE(g->erase(1));
  EXPECT_EQ(b.chip().memory.at(0x1FFF), 0xFF);
  EXPECT_EQ(b.chip().memory.at(0x2000), 0);
  EXPECT_EQ(b.mistakes(), 0u);
}

TEST_F(SpiNorChip, FindsNoChip) {
  EXPECT_EQ(error_of(probe({1 * mib, true, false, false, 0xFF'FFFF})), error::not_found);
  EXPECT_EQ(error_of(probe({1 * mib, true, false, false, 0})), error::not_found);
  EXPECT_EQ(error_of(probe({1 * mib, true, false, true, 0x01'2018})), error::unsupported_operation);
}

TEST_F(SpiNorChip, WakesAndWaitsForTheChip) {
  b.chip().asleep = true;
  EXPECT_TRUE(probe({}));
  b.chip().busy = 50; // an erase from before a reset
  EXPECT_TRUE(probe({}));
}

TEST_F(SpiNorChip, NoticesProtection) {
  auto f = probe({});
  ASSERT_TRUE(f);
  b.chip().protection = 0x40 | 0x1C;
  EXPECT_EQ(error_of(f->erase(0)), error::io_error);
  ASSERT_TRUE(f->clear_protection());
  EXPECT_EQ(b.chip().protection, 0x40); // the other bits stay
  ASSERT_TRUE(f->erase(0));
  b.chip().protection = 0x1C;
  const auto data = pattern<4>(1);
  EXPECT_EQ(error_of(f->program(0, data)), error::io_error);
  EXPECT_EQ(b.mistakes(), 0u);
}

TEST_F(SpiNorChip, TimesOut) {
  auto f = probe({});
  ASSERT_TRUE(f);
  b.chip().busy = 1'000'000; // ignores the write enable
  EXPECT_EQ(error_of(f->erase(0)), error::io_error);
}

TEST(SpiGpio, KeepsToEveryMode) {
  for (std::uint8_t mode = 0; mode < 4; ++mode) {
    const test_cell<echo_pins> lines{};
    lines->mode = mode;
    lines->clock = (mode & 2) != 0;
    const test_cell<hw::spi_gpio<echo_pins>> controller(*lines);
    const test_cell<hw::spi_device<hw::spi_gpio<echo_pins>>> device(*controller, hw::spi_config{0, mode});
    const hw::spi_ref spi(*device);
    const reloco::array<std::byte, 3> out{std::byte{0x12}, std::byte{0x80}, std::byte{0x01}};
    reloco::array<std::byte, 3> in{};
    ASSERT_TRUE(spi.exchange(out, in));
    EXPECT_EQ(in, (reloco::array<std::byte, 3>{std::byte{0xA5}, std::byte{0x12}, std::byte{0x80}})) << int{mode};
    EXPECT_EQ(lines->previous, 0x01u);
    EXPECT_EQ(lines->mistakes, 0u) << int{mode};
  }
}

TEST(SpiGpio, WaitsForTheDevice) {
  const test_cell<echo_pins> lines{};
  const test_cell<hw::spi_gpio<echo_pins>> controller(*lines);
  const test_cell<hw::spi_device<hw::spi_gpio<echo_pins>>> device(*controller, hw::spi_config{0, 0});
  reloco::array<std::byte, 2> command{std::byte{0x80}, std::byte{0x01}};
  reloco::array<std::byte, 1> in{std::byte{0xFF}};
  hw::spi_transfer t;
  t.waits = true;
  t.in = in;
  t.command = command;
  EXPECT_TRUE(hw::spi_ref(*device).transfer(t)); // The 1 comes back after another byte, and then that byte.
  EXPECT_EQ(in[0], std::byte{0});
  const reloco::array<std::byte, 1> never{std::byte{0x80}};
  lines->previous = 0;
  t.command = never;
  EXPECT_EQ(error_of(hw::spi_ref(*device).transfer(t)), error::timed_out);
  EXPECT_FALSE(lines->selected);
}

TEST(SpiRef, ChecksWhatItIsAsked) {
  const hw::spi_ref none;
  EXPECT_FALSE(none);
  EXPECT_EQ(error_of(none.write({})), error::unsupported_operation);
  const test_cell<echo_pins> lines{};
  const test_cell<hw::spi_gpio<echo_pins>> controller(*lines);
  const test_cell<hw::spi_device<hw::spi_gpio<echo_pins>>> device(*controller, hw::spi_config{0, 4});
  reloco::array<std::byte, 2> two{};
  EXPECT_EQ(error_of(hw::spi_ref(*device).write(two)), error::invalid_argument); // there is no mode 4
  EXPECT_EQ(error_of(hw::spi_ref(*device).exchange(two, {})), error::invalid_argument);
}

TEST(SpiSifive, SetsTheClock) {
  const sifive_bench b;
  ASSERT_TRUE(hw::spi_ref(*b.device).write({}));
  EXPECT_EQ(b.regs->model.divider, 24u); // 500 MHz / 50
}

} // namespace
