// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "register_model.hpp"
#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/dma_region.hpp>
#include <structo/hw/block_device_ref.hpp>
#include <structo/hw/mmc_card.hpp>
#include <structo/hw/sdhci.hpp>

#include <reloco/array.hpp>

#include <cstdint>
#include <vector>

using namespace structo;
using reloco::error;

namespace {

template <typename T> error error_of(const reloco::result<T> &r) { return r ? error{} : r.error(); }

struct barrier_env : ticking_env {
  void barrier() const noexcept {}
};

enum class card_type : std::uint8_t { none, sd_old, sdhc, emmc };

/** What a card answers, and its memory: 4 MiB. For an eMMC, 128 KiB of each boot partition and of the RPMB more. */
struct card_model {
  static constexpr std::size_t main_size = std::size_t{4} << 20, small = 128 * 1024;
  card_type type = card_type::sdhc;
  std::vector<std::uint8_t> memory = std::vector<std::uint8_t>(main_size + 3 * small, std::uint8_t{0});
  reloco::array<std::uint8_t, 512> ext_csd{};
  unsigned board_lines = 8;
  bool protected_boot = false;

  enum class state : std::uint32_t {
    idle = 0,
    ready = 1,
    identify = 2,
    standby = 3,
    transfer = 4,
    data = 5,
    receive = 6
  };
  state now = state::idle;
  std::uint32_t address = 0, errors = 0;
  bool application = false;
  unsigned starting = 0; // how often it still says that it is not ready
  unsigned busy = 0;     // how many times CMD13 says so
  unsigned lines = 1;
  bool fast = false;
  bool faster = false;       // after the data of the command that says so
  std::uint32_t counted = 0; // by CMD23
  unsigned mistakes = 0, stops = 0, switches = 0;

  // The data of the command that runs.
  std::size_t at = 0;
  bool endless = false;
  reloco::array<std::uint8_t, 512> special{};
  std::size_t special_size = 0;
  std::vector<std::uint32_t> commands{};

  bool is_emmc() const { return type == card_type::emmc; }
  bool by_blocks() const { return type != card_type::sd_old; }

  void become(card_type t) {
    type = t;
    ext_csd.fill(0);
    ext_csd[212] = main_size / 512 & 0xFF;
    ext_csd[213] = main_size / 512 >> 8;
    ext_csd[226] = ext_csd[168] = 1;
    ext_csd[196] = 7;
  }
  std::uint32_t status() const {
    return errors | static_cast<std::uint32_t>(now) << 9 | (busy == 0 ? 1u << 8 : 0u) | (application ? 1u << 5 : 0u);
  }
  std::size_t partition_start() const {
    const std::size_t p = is_emmc() ? ext_csd[179] & 7u : 0;
    return p == 0 ? 0 : main_size + (p - 1) * small;
  }
  std::size_t partition_size() const { return partition_start() == 0 ? main_size : small; }

  static void set(reloco::array<std::uint32_t, 4> &r, unsigned high, unsigned low, std::uint32_t v) {
    for (unsigned i = low; i <= high; ++i, v >>= 1)
      r[3 - i / 32] |= (v & 1) << (i % 32);
  }

  /** The words of the response; none if it does not answer. */
  bool command(std::uint32_t index, std::uint32_t argument, reloco::array<std::uint32_t, 4> &r) {
    commands.push_back(index | (application ? 0x100u : 0u));
    const bool special_command = application;
    r.fill(0);
    if (type == card_type::none)
      return false;
    special_size = 0;
    if (index == 0) {
      now = state::idle;
      address = 0;
      lines = 1;
      starting = 3;
      application = false;
      return false;
    }
    if (special_command) {
      application = false;
      switch (index) {
      case 41:
        r[0] = 0x00FF'8000;
        if (starting != 0 && argument != 0) {
          --starting;
          return true;
        }
        mistakes += (argument >> 30 & 1) != (by_blocks() ? 1u : 0u) || (argument & 0x00FF'8000) == 0 ? 1 : 0;
        now = state::ready;
        r[0] |= 1u << 31 | (by_blocks() ? 1u << 30 : 0u);
        return true;
      case 6:
        lines = argument == 2 ? 4 : 1;
        r[0] = status();
        return true;
      case 51:
        special.fill(0);
        special[0] = type == card_type::sd_old ? 0x00 : 0x02;
        special[1] = 0x05;
        special_size = 8;
        r[0] = status();
        return true;
      default:
        return false;
      }
    }
    switch (index) {
    case 1:
      if (!is_emmc())
        return false;
      r[0] = 0x00FF'8080;
      if (starting != 0) {
        --starting;
        return true;
      }
      now = state::ready;
      r[0] |= 3u << 30;
      return true;
    case 2:
      mistakes += now != state::ready ? 1 : 0;
      now = state::identify;
      r = {0x1234'5678, 0x9ABC'DEF0, 0x0F1E'2D3C, 0x4B5A'6900};
      return true;
    case 3:
      mistakes += now != state::identify ? 1 : 0;
      now = state::standby;
      if (is_emmc()) {
        address = argument;
        r[0] = status();
      } else {
        address = 0xB00B'0000;
        r[0] = address | 0xFFFF; // nothing here is an error
      }
      return true;
    case 6:
      if (is_emmc()) {
        if ((argument >> 24) == 3) {
          ext_csd[argument >> 16 & 0xFF] = static_cast<std::uint8_t>(argument >> 8);
          if ((argument >> 16 & 0xFF) == 183)
            lines = (argument >> 8 & 3) == 2 ? 8 : (argument >> 8 & 3) == 1 ? 4 : 1;
          if ((argument >> 16 & 0xFF) == 185)
            fast = true;
        }
        ++switches;
        busy = 2;
      } else {
        special.fill(0);
        special[13] = 0x03;
        special[16] = 0x01;
        special_size = 64;
        faster = (argument >> 31) != 0;
      }
      r[0] = status();
      return true;
    case 7:
      if (argument != address)
        return false;
      now = state::transfer;
      r[0] = status();
      return true;
    case 8:
      if (is_emmc()) {
        if (now != state::transfer)
          return false;
        special = ext_csd;
        special_size = 512;
        r[0] = status();
        return true;
      }
      r[0] = argument & 0xFFF;
      return type == card_type::sdhc;
    case 9:
      if (type == card_type::sdhc) {
        set(r, 127, 126, 1);
        set(r, 69, 48, main_size / (512 * 1024) - 1);
      } else if (type == card_type::sd_old) { // (1023 + 1) << (1 + 2) blocks of 512
        set(r, 83, 80, 9);
        set(r, 73, 62, 1023);
        set(r, 49, 47, 1);
      } else {
        set(r, 127, 126, 3);
        set(r, 125, 122, 4);
      }
      return argument == address;
    case 12:
      ++stops;
      if (now != state::data && now != state::receive)
        return false; // there is nothing to stop
      now = state::transfer;
      r[0] = status();
      return true;
    case 13:
      r[0] = status();
      errors = 0;
      busy -= busy != 0 ? 1 : 0;
      return argument == address;
    case 16:
      r[0] = status();
      return argument == 512;
    case 17:
    case 18:
    case 24:
    case 25: {
      mistakes += now != state::transfer || busy != 0 ? 1 : 0;
      at = by_blocks() ? std::size_t{argument} * 512 : argument;
      endless = index == 18 || index == 25;
      if (at % 512 != 0 || at >= partition_size())
        errors |= 1u << 31;
      if (protected_boot && index >= 24 && partition_start() != 0)
        errors |= 1u << 26;
      r[0] = status();
      if (errors == 0)
        now = index < 24 ? state::data : state::receive;
      else
        errors = 0;
      return true;
    }
    case 23:
      counted = argument;
      r[0] = status();
      return true;
    case 55:
      if (is_emmc())
        return false;
      application = true;
      r[0] = status();
      return true;
    default:
      return false;
    }
  }
  void block_done(bool last) {
    if (last && (!endless || counted != 0)) {
      now = state::transfer;
      counted = 0;
      busy = 2;
    }
  }
};

/** The standard controller, version 3, with ADMA2, high speed, 8 lines and 3.3 V. DMA memory is at 0x8000'0000. */
struct sdhci_model {
  using word = std::uint32_t;
  card_model card{};
  std::vector<std::uint8_t> memory = std::vector<std::uint8_t>(80 * 1024, std::uint8_t{0});
  std::uint32_t caps = 0x05EC'3200;
  std::uint32_t version = 2;
  bool inserted = true, writable = true;
  std::uint32_t fail_data = 0; // the error of the next block of data

  std::uint32_t block = 0, argument = 0, mode = 0, control = 0, clock = 0, status = 0, enabled = 0, table = 0;
  reloco::array<std::uint32_t, 4> response{};
  reloco::array<std::uint8_t, 2048> buffer{};
  std::size_t in_buffer = 0, left = 0;
  bool reading = false, running = false;
  unsigned mistakes = 0;

  std::size_t block_size() const { return block & 0xFFF; }

  std::uint32_t read(std::uint64_t a) {
    switch (a) {
    case 0x10:
    case 0x14:
    case 0x18:
    case 0x1C:
      return response[static_cast<std::size_t>((a - 0x10) / 4)];
    case 0x20: {
      mistakes += !running || !reading ? 1 : 0;
      std::uint32_t v = 0;
      for (std::size_t i = 0; i < 4; ++i)
        v |= std::uint32_t{buffer[in_buffer++]} << (8 * i);
      if (in_buffer == block_size())
        next_block();
      return v;
    }
    case 0x24:
      return (inserted ? 1u << 16 : 0u) | 1u << 17 | (writable ? 1u << 19 : 0u) | (running ? 2u : 0u);
    case 0x28:
      return control;
    case 0x2C:
      return clock | ((clock & 1) != 0 ? 2u : 0u);
    case 0x30:
      return status;
    case 0x40:
      return caps;
    case 0xFC:
      return version << 16;
    default:
      return 0;
    }
  }
  void write(std::uint64_t a, std::uint32_t v) {
    switch (a) {
    case 0x04:
      block = v;
      break;
    case 0x08:
      argument = v;
      break;
    case 0x0C:
      mode = v & 0xFFFF;
      run(v >> 16);
      break;
    case 0x20:
      mistakes += !running || reading ? 1 : 0;
      for (std::size_t i = 0; i < 4; ++i, v >>= 8)
        buffer[in_buffer++] = static_cast<std::uint8_t>(v);
      if (in_buffer == block_size()) {
        to_card();
        next_block();
      }
      break;
    case 0x28:
      control = v;
      break;
    case 0x2C:
      if ((v >> 24 & 1) != 0) {
        control = clock = status = enabled = 0;
        running = false;
        break;
      }
      if ((v >> 26 & 1) != 0)
        running = false;
      mistakes += ((v ^ clock) & 0xFFC0) != 0 && (clock & 4) != 0 ? 1 : 0; // the divider, while the clock runs
      clock = v & 0x00FF'FFFF;
      break;
    case 0x30:
      status &= ~v;
      break;
    case 0x34:
      enabled = v;
      break;
    case 0x58:
      table = v;
      break;
    default:
      break;
    }
  }

  void raise(std::uint32_t bits) {
    status |= bits & enabled;
    if ((status >> 16) != 0)
      status |= 1u << 15;
  }
  unsigned lines() const { return (control & 0x20) != 0 ? 8 : (control & 2) != 0 ? 4 : 1; }
  /** Data arrives only if both ends use the same lines, and there are that many. */
  bool lines_fit() const {
    return lines() == card.lines && lines() <= card.board_lines && ((control & 4) != 0) == card.fast;
  }

  void run(std::uint32_t code) {
    mistakes += (clock & 5) != 5 || (control & 0x100) == 0 || (status & 0xFFFF'7FFF) != 0 ? 1 : 0;
    const std::uint32_t index = code >> 8 & 0x3F;
    reloco::array<std::uint32_t, 4> r{};
    const bool answers = card.command(index, argument, r);
    if ((code & 3) != 0) {
      if (!answers)
        return raise(1u << 16);
      if ((code & 3) == 1) // without the checksum
        response = {r[3] >> 8 | r[2] << 24, r[2] >> 8 | r[1] << 24, r[1] >> 8 | r[0] << 24, r[0] >> 8};
      else
        response[0] = r[0];
    }
    raise(1);
    if ((code & 3) == 3)
      raise(2);
    if ((code & 0x20) == 0)
      return;
    if (card.special_size == 0 && card.now != card_model::state::data && card.now != card_model::state::receive)
      return; // the card refused: no data comes
    running = true;
    reading = (mode & 0x10) != 0;
    left = block >> 16;
    in_buffer = 0;
    mistakes += (mode & 2) == 0 || left == 0 || ((mode & 0x20) != 0) != (index == 18 || index == 25) ? 1 : 0;
    if ((mode & 1) != 0)
      return dma();
    if (reading)
      from_card();
    else
      raise(0x10);
  }
  bool broken() {
    std::uint32_t e = fail_data;
    fail_data = 0;
    if (e == 0 && !lines_fit())
      e = 1u << 21;
    if (e == 0)
      return false;
    running = false;
    raise(e);
    return true;
  }
  void from_card() {
    if (broken())
      return;
    const std::size_t n = block_size();
    if (card.special_size != 0) {
      mistakes += n != card.special_size ? 1 : 0;
      for (std::size_t i = 0; i < n; ++i)
        buffer[i] = card.special[i];
    } else {
      for (std::size_t i = 0; i < n; ++i)
        buffer[i] = card.memory.at(card.partition_start() + card.at + i);
      card.at += n;
    }
    in_buffer = 0;
    raise(0x20);
  }
  void to_card() {
    for (std::size_t i = 0; i < block_size(); ++i)
      card.memory.at(card.partition_start() + card.at + i) = buffer[i];
    card.at += block_size();
  }
  void next_block() {
    in_buffer = 0;
    if (--left != 0) {
      if (reading)
        from_card();
      else if (!broken())
        raise(0x10);
      return;
    }
    running = false;
    card.fast = card.fast || card.faster;
    card.faster = false;
    if (card.special_size == 0) {
      card.block_done(true);
      if ((mode & 4) != 0) {
        reloco::array<std::uint32_t, 4> r{};
        (void)card.command(12, 0, r);
        card.busy = reading ? 0 : 3;
      }
      if (reading)
        card.busy = 0;
    }
    raise(2);
  }
  std::uint32_t descriptor(std::size_t at) const {
    std::uint32_t v = 0;
    for (std::size_t i = 4; i-- != 0;)
      v = v << 8 | memory.at(at + i);
    return v;
  }
  void dma() {
    mistakes += (control & 0x18) != 0x10 ? 1 : 0;
    std::size_t d = table - 0x8000'0000;
    while (running) {
      const std::uint32_t head = descriptor(d), from = descriptor(d + 4) - 0x8000'0000;
      mistakes += (head & 0x31) != 0x21 || (head >> 16) % block_size() != 0 ? 1 : 0;
      for (std::size_t done = 0; done < head >> 16 && running; done += block_size()) {
        if (reading) {
          from_card();
          if (!running)
            return;
          for (std::size_t i = 0; i < block_size(); ++i)
            memory.at(from + done + i) = buffer[i];
        } else {
          if (broken())
            return;
          for (std::size_t i = 0; i < block_size(); ++i)
            buffer[i] = memory.at(from + done + i);
          to_card();
        }
        mistakes += left == 1 && (head & 2) == 0 ? 1 : 0;
        next_block_dma();
      }
      d += 8;
    }
  }
  void next_block_dma() {
    if (left > 1) {
      --left;
      return;
    }
    next_block();
  }
};

using regs_type = register_model<sdhci_model>;
using host_type = hw::sdhci<barrier_env>;
using card = hw::mmc_card<host_type, barrier_env>;

struct setup {
  card_type type = card_type::sdhc;
  bool dma = false;
};

template <std::size_t N> reloco::array<std::byte, N> pattern(unsigned seed) {
  reloco::array<std::byte, N> out{};
  for (std::size_t i = 0; i < N; ++i)
    out[i] = static_cast<std::byte>((seed + i * 37 + i / 512) & 0xFF);
  return out;
}

struct bench {
  test_cell<regs_type> regs{};
  barrier_env env{};
  test_cell<host_type> host;

  static constexpr std::size_t transfer = 72 * 1024;
  explicit bench(const setup &s, const hw::sdhci_options &opts = {})
      : host(io_space_ref<device_io_space>(*regs), env,
             s.dma ? dma_region(reloco::span<std::uint8_t>(regs->model.memory).first(host_type::dma_bytes(transfer)),
                                dma_region::bus_address{0x8000'0000})
                   : dma_region(),
             opts) {
    regs->model.card.become(s.type);
  }
  bench(const bench &) = delete;
  bench &operator=(const bench &) = delete;

  card_model &chip() const { return regs->model.card; }
  unsigned mistakes() const { return regs->mistakes + regs->model.mistakes + regs->model.card.mistakes; }
  auto open() const {
    reloco::array<std::byte, 512> work;
    const auto started = host->start();
    return started ? card::try_open(*host, env, work) : reloco::result<card>(reloco::unexpected(started.error()));
  }
};

class Mmc : public ::testing::TestWithParam<setup> {
protected:
  const bench b{GetParam()};
};

TEST_P(Mmc, FindsTheCard) {
  const auto c = b.open();
  ASSERT_TRUE(c);
  const hw::mmc_card_info &i = c->info();
  const card_type type = GetParam().type;
  EXPECT_EQ(i.kind, type == card_type::emmc ? hw::mmc_kind::emmc : hw::mmc_kind::sd);
  EXPECT_EQ(i.blocks, card_model::main_size / 512);
  EXPECT_EQ(i.cid, (reloco::array<std::uint32_t, 4>{0x1234'5678, 0x9ABC'DEF0, 0x0F1E'2D3C, 0x4B5A'6900}));
  EXPECT_EQ(i.bus.width, type == card_type::emmc ? 8 : 4);
  EXPECT_EQ(i.bus.high_speed, type != card_type::sd_old);
  EXPECT_FALSE(i.read_only);
  EXPECT_EQ(b.host->uses_dma(), GetParam().dma);
  EXPECT_EQ(b.mistakes(), 0u);
}

TEST_P(Mmc, ReadsAndWrites) {
  auto c = b.open();
  ASSERT_TRUE(c);
  const hw::block_device_ref disk(*c);
  EXPECT_EQ(disk.block_count(), card_model::main_size / 512);
  const auto one = pattern<512>(3);
  ASSERT_TRUE(disk.try_write_blocks(5, one));
  EXPECT_EQ(b.chip().stops, 0u);
  // More than one transfer, and more than one descriptor, by DMA.
  std::vector<std::byte> data(200 * 512), got(200 * 512);
  for (std::size_t i = 0; i < data.size(); ++i)
    data.at(i) = static_cast<std::byte>((i * 7 + i / 512) & 0xFF);
  ASSERT_TRUE(disk.try_write_blocks(1000, data));
  for (std::size_t i = 0; i < data.size(); ++i)
    ASSERT_EQ(b.chip().memory.at(512'000 + i), std::to_integer<unsigned>(data.at(i))) << i;
  EXPECT_EQ(b.chip().memory.at(511'999), 0);
  EXPECT_EQ(b.chip().memory.at(512'000 + data.size()), 0);
  ASSERT_TRUE(disk.try_read_blocks(1000, got));
  EXPECT_EQ(got, data);
  EXPECT_EQ(b.chip().stops, GetParam().dma ? 4u : 2u);
  reloco::array<std::byte, 512> first{};
  ASSERT_TRUE(disk.try_read_blocks(5, first));
  EXPECT_EQ(first, one);
  const std::uint64_t all = disk.block_count();
  EXPECT_TRUE(disk.try_read_blocks(all - 1, first));
  EXPECT_FALSE(disk.try_read_blocks(all, first));
  EXPECT_EQ(error_of(c->try_read_blocks(all - 1, reloco::span<std::byte>(got).first(1024))), error::out_of_range);
  EXPECT_EQ(error_of(c->try_read_blocks(0, first.as_span().first(100))), error::invalid_argument);
  EXPECT_EQ(b.mistakes(), 0u);
}

// Some controllers fail with more than one block in a command.
TEST_P(Mmc, UsesOneBlockAtATime) {
  hw::sdhci_options opts;
  opts.max_blocks = 1;
  const bench one(GetParam(), opts);
  one.chip().ext_csd[166] = 0x10; // an eMMC that could write 8 KiB of its RPMB at once
  auto c = one.open();
  ASSERT_TRUE(c);
  one.chip().commands.clear();
  const auto data = pattern<5 * 512>(4);
  reloco::array<std::byte, 5 * 512> got{};
  ASSERT_TRUE(c->try_write_blocks(9, data));
  ASSERT_TRUE(c->try_read_blocks(9, got));
  EXPECT_EQ(got, data);
  for (const std::uint32_t i : one.chip().commands)
    EXPECT_TRUE(i == 13 || i == 17 || i == 24) << i;
  if (GetParam().type == card_type::emmc) {
    EXPECT_EQ(c->info().rpmb_atomic_blocks, 32u);
    EXPECT_EQ(c->rpmb_port().rpmb_most_written(), 1u); // but the controller cannot
    EXPECT_EQ(c->rpmb_port().rpmb_most_read(), 1u);
  }
  EXPECT_EQ(one.mistakes(), 0u);
}

TEST_P(Mmc, GoesOnAfterAnError) {
  auto c = b.open();
  ASSERT_TRUE(c);
  std::vector<std::byte> data(4 * 512);
  for (const std::uint32_t e : {1u << 20, 1u << 21}) {
    b.regs->model.fail_data = e;
    EXPECT_EQ(error_of(c->try_read_blocks(1, data)), e == 1u << 20 ? error::timed_out : error::io_error);
    EXPECT_TRUE(c->try_read_blocks(1, data));
    b.regs->model.fail_data = e;
    EXPECT_FALSE(c->try_write_blocks(1, data));
    EXPECT_TRUE(c->try_write_blocks(1, data));
  }
  b.chip().errors = 1u << 19;
  EXPECT_EQ(error_of(c->try_read_blocks(1, data)), error::io_error);
  EXPECT_TRUE(c->try_read_blocks(1, data));
  EXPECT_EQ(b.mistakes(), 0u);
}

INSTANTIATE_TEST_SUITE_P(Cards, Mmc,
                         ::testing::Values(setup{card_type::sd_old, false}, setup{card_type::sd_old, true},
                                           setup{card_type::sdhc, false}, setup{card_type::sdhc, true},
                                           setup{card_type::emmc, false}, setup{card_type::emmc, true}));

TEST(Emmc, HasPartitions) {
  const bench b({card_type::emmc, true});
  auto c = b.open();
  ASSERT_TRUE(c);
  EXPECT_EQ(c->info().boot_blocks, 256u);
  EXPECT_EQ(c->info().rpmb_blocks, 256u);
  auto first = c->boot_partition(0), second = c->boot_partition(1);
  const auto one = pattern<512>(1), two = pattern<512>(2), three = pattern<512>(3);
  ASSERT_TRUE(hw::block_device_ref(first).try_write_blocks(7, one));
  ASSERT_TRUE(hw::block_device_ref(second).try_write_blocks(7, two));
  ASSERT_TRUE(c->try_write_blocks(7, three));
  const auto &memory = b.chip().memory;
  EXPECT_EQ(memory.at(card_model::main_size + 7 * 512), 1);
  EXPECT_EQ(memory.at(card_model::main_size + card_model::small + 7 * 512), 2);
  EXPECT_EQ(memory.at(7 * 512), 3);
  reloco::array<std::byte, 512> got{};
  ASSERT_TRUE(second.try_read_blocks(7, got));
  EXPECT_EQ(got, two);
  EXPECT_EQ(error_of(first.try_read_blocks(256, got)), error::out_of_range);
  EXPECT_EQ(c->boot_partition(2).block_count(), 0u);
  b.chip().protected_boot = true;
  EXPECT_EQ(error_of(first.try_write_blocks(0, one)), error::permission_denied);
  EXPECT_TRUE(first.try_read_blocks(0, got));
  EXPECT_EQ(b.mistakes(), 0u);
}

TEST(Emmc, SendsRpmbFrames) {
  const bench b({card_type::emmc, false});
  auto c = b.open();
  ASSERT_TRUE(c);
  auto port = c->rpmb_port();
  const auto frame = pattern<512>(9);
  b.chip().commands.clear();
  ASSERT_TRUE(port.rpmb_send(frame, true));
  EXPECT_EQ(b.chip().ext_csd[179] & 7, 3);
  EXPECT_EQ(b.chip().memory.at(card_model::main_size + 2 * card_model::small), 9);
  reloco::array<std::byte, 512> got{};
  ASSERT_TRUE(port.rpmb_receive(got));
  EXPECT_EQ(got, frame);
  std::vector<std::uint32_t> sent;
  for (const std::uint32_t i : b.chip().commands)
    if (i != 13)
      sent.push_back(i);
  EXPECT_EQ(sent, (std::vector<std::uint32_t>{6, 23, 25, 23, 18}));
  EXPECT_EQ(b.chip().stops, 0u);
  EXPECT_EQ(error_of(port.rpmb_send(frame.as_span().first(256), false)), error::invalid_argument);
  EXPECT_EQ(port.rpmb_most_written(), 1u); // this one does not say that it can write more at once
  EXPECT_GE(port.rpmb_most_read(), 8u);
  const auto many = pattern<4 * 512>(3);
  reloco::array<std::byte, 4 * 512> back{};
  ASSERT_TRUE(port.rpmb_send(many, true));
  ASSERT_TRUE(port.rpmb_receive(back));
  EXPECT_EQ(back, many);
  ASSERT_TRUE(c->try_read_blocks(0, got)); // back in the main partition
  EXPECT_EQ(b.chip().ext_csd[179] & 7, 0);
  EXPECT_EQ(b.mistakes(), 0u);
}

TEST(Emmc, FindsHowManyLinesThereAre) {
  for (const unsigned lines : {1u, 4u, 8u}) {
    const bench b({card_type::emmc, false});
    b.chip().board_lines = lines;
    const auto c = b.open();
    ASSERT_TRUE(c) << lines;
    EXPECT_EQ(c->info().bus.width, lines);
    reloco::array<std::byte, 512> got{};
    EXPECT_TRUE(c->try_read_blocks(0, got));
  }
}

TEST(Sdhci, FindsNoCard) {
  const bench b({card_type::none, false});
  EXPECT_EQ(error_of(b.open()), error::not_found);
  b.regs->model.inserted = false;
  const auto there = b.host->card_present();
  ASSERT_TRUE(there);
  EXPECT_FALSE(*there);
  b.regs->model.caps = 0xFFFF'FFFF;
  EXPECT_EQ(error_of(b.host->start()), error::not_found);
}

TEST(Sdhci, ObeysTheSwitchOfACard) {
  const bench b({card_type::sdhc, false});
  b.regs->model.writable = false;
  auto c = b.open();
  ASSERT_TRUE(c);
  EXPECT_TRUE(hw::block_device_ref(*c).is_read_only());
  const auto one = pattern<512>(1);
  EXPECT_EQ(error_of(c->try_write_blocks(0, one)), error::permission_denied);
}

TEST(Sdhci, DividesTheClock) {
  const auto divider = [](const bench &b, std::uint32_t hz) {
    EXPECT_TRUE(b.host->start());
    EXPECT_TRUE(b.host->set_bus({hz, 1, false}));
    return b.regs->model.clock >> 6 & 0x3FF;
  };
  const bench b({card_type::none, false}); // 50 MHz
  EXPECT_EQ(divider(b, 50'000'000), 0u << 2);
  EXPECT_EQ(divider(b, 25'000'000), 1u << 2);
  EXPECT_EQ(divider(b, 24'000'000), 2u << 2);
  EXPECT_EQ(divider(b, 400'000), 63u << 2);
  hw::sdhci_options opts;
  opts.input_hz = 208'000'000;
  const bench fast({card_type::none, false}, opts);
  EXPECT_EQ(divider(fast, 400'000), (260u & 0xFF) << 2 | 1); // the upper bits come below
  const bench old({card_type::none, false});
  old.regs->model.version = 1;
  EXPECT_EQ(divider(old, 400'000), 64u << 2); // 390 kHz
  EXPECT_EQ(divider(old, 50'000'000), 0u);
}

TEST(Sdhci, RefusesDmaMemoryItCannotReach) {
  const test_cell<regs_type> regs{};
  const barrier_env env{};
  reloco::array<std::uint8_t, 2048> memory{};
  host_type host(io_space_ref<device_io_space>(*regs), env, dma_region(memory, dma_region::bus_address{0x1'0000'0000}));
  EXPECT_EQ(error_of(host.start()), error::invalid_argument);
}

} // namespace
