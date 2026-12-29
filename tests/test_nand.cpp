// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "nand_model.hpp"
#include "register_model.hpp"
#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/hw/nand_disk.hpp>
#include <structo/hw/onfi_nand.hpp>
#include <structo/hw/spi_nand.hpp>

#include <reloco/array.hpp>
#include <reloco/string_view.hpp>

#include <cstdint>
#include <map>
#include <vector>

using namespace structo;
using reloco::error;

namespace {

template <typename T> error error_of(const reloco::result<T> &r) { return r ? error{} : r.error(); }

using bytes = std::vector<std::byte>;

reloco::span<std::byte> all(bytes &b RELOCO_LIFETIMEBOUND) { return reloco::span<std::byte>(b); }
bytes copy_of(reloco::span<const std::byte> s) {
  bytes out;
  for (const std::byte b : s) {
    out.push_back(b);
  }
  return out;
}
bool yes(const reloco::result<bool> &r) {
  EXPECT_TRUE(r.has_value());
  return r.has_value() && *r;
}

/** What write number @p n puts into @p block. */
void content(std::uint32_t block, std::uint32_t n, reloco::span<std::byte> out) {
  std::uint32_t x = block * 2654435761U ^ n * 40503U;
  for (std::size_t i = 0; i < out.size(); ++i) {
    x = x * 1664525U + 1013904223U;
    out[i] = static_cast<std::byte>(x >> 24U);
  }
  for (std::size_t i = 0; i < 4; ++i) {
    out[i] = static_cast<std::byte>(n >> (8 * i) & 0xFF);
  }
}

/** Every write there was, and which of them the disk may show. */
struct history {
  std::map<std::uint32_t, std::vector<std::uint32_t>> writes{}; // of each block, in order
  std::uint32_t done = 0;                                       // the last that began
  std::uint32_t safe = 0;                                       // everything up to it must be there

  /** Whether the disk is as it was after some write from `safe` to `done`; the later ones never happened then. */
  template <typename Disk> bool matches(Disk &disk) {
    std::uint32_t low = safe;
    std::uint32_t high = done;
    bytes got(disk.block_size());
    bytes want(disk.block_size());
    for (std::uint32_t b = 0; b < disk.block_count(); ++b) {
      if (!disk.read(b, reloco::span<std::byte>(got))) {
        return false;
      }
      std::uint32_t n = 0;
      for (std::size_t i = 0; i < 4; ++i) {
        n |= std::to_integer<std::uint32_t>(got.at(i)) << (8 * i);
      }
      all(want).fill(std::byte{0});
      const std::vector<std::uint32_t> &list = writes[b];
      std::size_t at = 0;
      if (n != 0) {
        content(b, n, reloco::span<std::byte>(want));
        while (at < list.size() && list.at(at) != n) {
          ++at;
        }
        if (at == list.size()) {
          return false;
        }
        low = std::max(low, n);
        ++at;
      }
      if (got != want) {
        return false;
      }
      if (at < list.size()) {
        high = std::min(high, list.at(at) - 1);
      }
    }
    if (low > high) {
      return false;
    }
    for (auto &[b, list] : writes) {
      while (!list.empty() && list.at(list.size() - 1) > high) {
        list.resize(list.size() - 1);
      }
    }
    safe = high; // the check does not flush, so it is the caller's to say what is safe
    return true;
  }
};

constexpr hw::nand_geometry small{512, 16, 16, 40};
using disk_type = hw::nand_disk<model_pages>;

template <typename Disk> reloco::result<void> put(Disk &disk, history &h, std::uint32_t block) {
  bytes data(disk.block_size());
  h.writes[block].push_back(++h.done);
  content(block, h.done, reloco::span<std::byte>(data));
  return disk.write(block, reloco::span<const std::byte>(data));
}
template <typename Disk> reloco::result<void> settle(Disk &disk, history &h) {
  auto r = disk.flush();
  if (r) {
    h.safe = h.done;
  }
  return r;
}

TEST(NandDisk, KeepsWhatIsWritten) {
  const test_cell<nand_model> chip(small);
  const test_cell<model_pages> pages(*chip);
  const test_cell<bytes> buffers(3 * small.page_size);
  {
    const test_cell<disk_type> disk(*pages, all(*buffers));
    EXPECT_EQ(error_of(disk->mount()), error::not_found);
    bytes one(512);
    EXPECT_EQ(error_of(disk->read(0, reloco::span<std::byte>(one))), error::invalid_state);
    ASSERT_TRUE(disk->format());
    EXPECT_GT(disk->block_count(), 350U);
    history h;
    for (int round = 0; round < 3; ++round) {
      for (std::uint32_t b = 0; b < disk->block_count(); ++b) {
        ASSERT_TRUE(put(*disk, h, b)) << round << ' ' << b;
      }
      ASSERT_TRUE(h.matches(*disk));
    }
    h.safe = h.done;
    ASSERT_TRUE(disk->flush());
    const test_cell<disk_type> again(*pages, all(*buffers));
    ASSERT_TRUE(again->mount());
    EXPECT_TRUE(h.matches(*again));
    EXPECT_EQ(error_of(again->write(again->block_count(), reloco::span<const std::byte>(one))), error::out_of_bounds);
    EXPECT_EQ(error_of(again->write(0, reloco::span<const std::byte>(one).first(100))), error::invalid_argument);
  }
  EXPECT_EQ(chip->mistakes, 0U);
}

TEST(NandDisk, SpreadsTheWear) {
  const test_cell<nand_model> chip(small);
  const test_cell<model_pages> pages(*chip);
  const test_cell<bytes> buffers(3 * small.page_size);
  const test_cell<disk_type> disk(*pages, all(*buffers));
  ASSERT_TRUE(disk->format());
  history h;
  for (std::uint32_t b = 0; b < disk->block_count(); ++b) {
    ASSERT_TRUE(put(*disk, h, b));
  }
  for (int i = 0; i < 6'000; ++i) { // always the same few
    ASSERT_TRUE(put(*disk, h, static_cast<std::uint32_t>(i % 5)));
  }
  EXPECT_TRUE(h.matches(*disk));
  unsigned least = ~0U;
  unsigned most = 0;
  for (const auto &b : chip->blocks) {
    least = std::min(least, b.erases);
    most = std::max(most, b.erases);
  }
  EXPECT_GT(least, 8U);
  EXPECT_LE(most - least, 2U);
  EXPECT_EQ(chip->mistakes, 0U);
}

TEST(NandDisk, SurvivesLossOfPowerAnywhere) {
  std::uint32_t seed = 7;
  auto next = [&] {
    seed = seed * 1664525U + 1013904223U;
    return seed >> 8U;
  };
  for (unsigned chips = 0; chips < 6; ++chips) {
    const test_cell<nand_model> chip(small);
    chip->random = chips + 1;
    chip->mark_factory_bad(0);
    chip->mark_factory_bad(7);
    const test_cell<model_pages> pages(*chip);
    const test_cell<bytes> buffers(3 * small.page_size);
    {
      const test_cell<disk_type> disk(*pages, all(*buffers), hw::nand_disk_options{4});
      ASSERT_TRUE(disk->format());
    }
    history h;
    for (unsigned life = 0; life < 60; ++life) {
      chip->dead = false;
      chip->steps_left = ~std::uint64_t{0};
      const test_cell<disk_type> disk(*pages, all(*buffers), hw::nand_disk_options{4});
      ASSERT_TRUE(disk->mount()) << chips << ' ' << life;
      ASSERT_TRUE(h.matches(*disk)) << chips << ' ' << life;
      // What was seen is written anew by nobody: only a flush makes it safe again, but it is there already.
      chip->steps_left = life % 3 == 0 ? next() % 40 : next() % 1500;
      const std::uint32_t range = life % 2 == 0 ? disk->block_count() : 30;
      while (!chip->dead) {
        if (next() % 16 == 0) {
          (void)settle(*disk, h);
        } else {
          (void)put(*disk, h, next() % range);
        }
      }
      ASSERT_EQ(chip->mistakes, 0U) << chips << ' ' << life;
    }
  }
}

TEST(NandDisk, LeavesBlocksThatFail) {
  for (unsigned chips = 0; chips < 8; ++chips) {
    const test_cell<nand_model> chip(small);
    chip->random = 100 + chips;
    const test_cell<model_pages> pages(*chip);
    const test_cell<bytes> buffers(3 * small.page_size);
    const test_cell<disk_type> disk(*pages, all(*buffers), hw::nand_disk_options{6});
    ASSERT_TRUE(disk->format());
    for (std::uint32_t b = 0; b < 5; ++b) {
      auto &block = chip->blocks.at(chip->next_random() % small.blocks);
      if (b % 2 == 0) {
        block.programs_until_failure = chip->next_random() % 100;
      } else {
        block.fails_to_erase = true;
      }
    }
    history h;
    for (std::uint32_t i = 0; i < 5'000; ++i) {
      ASSERT_TRUE(put(*disk, h, chip->next_random() % disk->block_count())) << chips << ' ' << i;
      if (i % 50 == 0) {
        ASSERT_TRUE(settle(*disk, h));
      }
    }
    ASSERT_TRUE(h.matches(*disk)) << chips;
    h.safe = h.done;
    ASSERT_TRUE(disk->flush());
    const test_cell<disk_type> again(*pages, all(*buffers), hw::nand_disk_options{6});
    ASSERT_TRUE(again->mount());
    EXPECT_TRUE(h.matches(*again)) << chips;
    unsigned bad = 0;
    for (std::uint32_t b = 0; b < small.blocks; ++b) {
      bad += chip->marked(b) ? 1U : 0U;
      EXPECT_TRUE(chip->marked(b) || chip->blocks.at(b).programs_until_failure != 0) << chips << ' ' << b;
    }
    EXPECT_GE(bad, 2U);
    EXPECT_LE(bad, 5U);
    EXPECT_EQ(chip->mistakes, 0U);
  }
}

TEST(NandDisk, TellsOfLostDataAndMovesWornData) {
  const test_cell<nand_model> chip(small);
  const test_cell<model_pages> pages(*chip);
  const test_cell<bytes> buffers(3 * small.page_size);
  const test_cell<disk_type> disk(*pages, all(*buffers));
  ASSERT_TRUE(disk->format());
  history h;
  for (std::uint32_t b = 0; b < 40; ++b) {
    ASSERT_TRUE(put(*disk, h, b));
  }
  ASSERT_TRUE(settle(*disk, h));
  // The page with block 3: it has its number in front.
  const auto page_of = [&](std::uint32_t n) {
    std::uint32_t found = 0;
    bytes want(512);
    content(n - 1, n, reloco::span<std::byte>(want));
    for (std::uint32_t p = 0; p < chip->pages.size(); ++p) {
      if (copy_of(chip->page(p).first(512)) == want) {
        found = p;
      }
    }
    return found;
  };
  const std::uint32_t before = page_of(4);
  chip->worn.push_back(before);
  bytes data(512);
  ASSERT_TRUE(disk->read(3, reloco::span<std::byte>(data)));
  ASSERT_TRUE(put(*disk, h, 100)); // takes the worn group along
  EXPECT_NE(page_of(4), before);

  chip->pages.at(page_of(6)) = nand_model::page_state::torn;
  chip->whole.at(page_of(6)) = 0;
  EXPECT_EQ(error_of(disk->read(5, reloco::span<std::byte>(data))), error::bad_message);
  for (std::uint32_t i = 0; i < 2'000; ++i) { // all blocks are emptied meanwhile
    ASSERT_TRUE(put(*disk, h, 50 + i % 20));
  }
  EXPECT_EQ(error_of(disk->read(5, reloco::span<std::byte>(data))), error::bad_message);
  ASSERT_TRUE(put(*disk, h, 5));
  EXPECT_TRUE(h.matches(*disk));
  EXPECT_EQ(chip->mistakes, 0U);
}

TEST(NandDisk, DamagedMap) {
  // The map of the last group in a block, and of one before that: the next group is found in different ways.
  for (const unsigned which : {0U, 1U, 2U, 3U}) {
    const bool needed = which % 2 != 0;
    const std::uint32_t block = which < 2 ? 3 : 10;
    const test_cell<nand_model> chip(small);
    const test_cell<model_pages> pages(*chip);
    const test_cell<bytes> buffers(3 * small.page_size);
    const test_cell<disk_type> disk(*pages, all(*buffers));
    ASSERT_TRUE(disk->format());
    history h;
    for (int round = 0; round < (needed ? 1 : 2); ++round) {
      for (std::uint32_t b = 0; b < 60; ++b) {
        ASSERT_TRUE(put(*disk, h, b));
      }
    }
    ASSERT_TRUE(settle(*disk, h));
    std::uint32_t page = 0;
    bytes want(512);
    content(block, block + 1, all(want));
    for (std::uint32_t p = 0; p < chip->pages.size(); ++p) {
      page = copy_of(chip->page(p).first(512)) == want ? p : page;
    }
    const std::uint32_t map = page / 8 * 8 + 7;
    ASSERT_EQ(chip->pages.at(map), nand_model::page_state::programmed);
    chip->pages.at(map) = nand_model::page_state::torn;
    chip->whole.at(map) = 0;
    reloco::result<void> r;
    for (std::uint32_t i = 0; i < 3'000 && r; ++i) {
      r = put(*disk, h, 260 + i % 50);
    }
    EXPECT_EQ(error_of(r), needed ? error::bad_message : error{});
    if (!needed) {
      EXPECT_TRUE(h.matches(*disk));
    }
    EXPECT_EQ(chip->mistakes, 0U);
  }
}

TEST(NandDisk, SeveralFailuresInOneGroup) {
  for (const bool damaged : {false, true}) {
    const test_cell<nand_model> chip(small);
    const test_cell<model_pages> pages(*chip);
    const test_cell<bytes> buffers(3 * small.page_size);
    const test_cell<disk_type> disk(*pages, all(*buffers), hw::nand_disk_options{4});
    ASSERT_TRUE(disk->format()); // takes the first group of block 0
    history h;
    ASSERT_TRUE(put(*disk, h, 40));
    ASSERT_TRUE(settle(*disk, h));
    chip->blocks.at(0).programs_until_failure = 3;
    chip->blocks.at(1).programs_until_failure = 2;
    chip->blocks.at(2).programs_until_failure = 5; // when it has what the others had, and two more
    for (std::uint32_t b = 0; b < 3; ++b) {
      ASSERT_TRUE(put(*disk, h, b));
    }
    if (damaged) { // the first of them, while it is only in the current group
      bytes want(512);
      content(0, 2, all(want));
      std::uint32_t page = 0;
      for (std::uint32_t p = 0; p < chip->pages.size(); ++p) {
        page = copy_of(chip->page(p).first(512)) == want ? p : page;
      }
      chip->pages.at(page) = nand_model::page_state::torn;
      chip->whole.at(page) = 0;
    }
    for (std::uint32_t b = 3; b < 20; ++b) {
      ASSERT_TRUE(put(*disk, h, b));
    }
    bytes got(512);
    if (damaged) {
      EXPECT_EQ(error_of(disk->read(0, all(got))), error::bad_message);
      ASSERT_TRUE(put(*disk, h, 0));
    }
    EXPECT_TRUE(h.matches(*disk));
    EXPECT_EQ(chip->mistakes, 0U);
  }
}

TEST(NandDisk, RefusesWhatDoesNotSuit) {
  const test_cell<nand_model> chip(small);
  const test_cell<model_pages> pages(*chip);
  const test_cell<bytes> buffers(3 * small.page_size);
  const test_cell<disk_type> little(*pages, all(*buffers).first(1000));
  EXPECT_EQ(error_of(little->format()), error::invalid_argument);
  EXPECT_EQ(little->block_count(), 0U);
  const test_cell<disk_type> disk(*pages, all(*buffers));
  ASSERT_TRUE(disk->format());
  const test_cell<disk_type> other(*pages, all(*buffers), hw::nand_disk_options{9});
  EXPECT_EQ(error_of(other->mount()), error::invalid_argument);
  for (std::uint32_t b = 0; b < 10; ++b) {
    chip->mark_factory_bad(b);
  }
  EXPECT_EQ(error_of(disk->format()), error::no_space);
}

void put_le(bytes &to, std::size_t at, std::size_t v, std::size_t n) {
  for (std::size_t i = 0; i < n; ++i) {
    to.at(at + i) = static_cast<std::byte>(v >> (8 * i) & 0xFF);
  }
}

/** The bytes of a parameter page; the first copy is damaged. */
bytes parameter_pages(const hw::nand_geometry &g, unsigned planes) {
  bytes one(256);
  put_le(one, 0, 0x49464E4F, 4);
  put_le(one, 80, g.page_size, 4);
  put_le(one, 84, g.spare_size, 2);
  put_le(one, 92, g.pages_per_block, 4);
  put_le(one, 96, g.blocks, 4);
  put_le(one, 100, 1, 1);
  put_le(one, 101, 0x23, 1);
  put_le(one, 113, planes, 1);
  std::uint32_t crc = 0x4F4E;
  for (std::size_t i = 0; i < 254; ++i) {
    crc ^= std::to_integer<std::uint32_t>(one.at(i)) << 8;
    for (int k = 0; k < 8; ++k) {
      crc = (crc << 1 ^ ((crc & 0x8000) != 0 ? 0x8005U : 0U)) & 0xFFFF;
    }
  }
  put_le(one, 254, crc, 2);
  bytes out;
  for (int i = 0; i < 3; ++i) {
    for (const std::byte b : one) {
      out.push_back(b);
    }
  }
  out.at(90) ^= std::byte{1};
  return out;
}

constexpr hw::nand_geometry usual{2048, 64, 64, 32};

/** A chip on a parallel bus. */
struct RELOCO_OWNER onfi_bus {
  nand_model &chip;
  ticking_env clock{};
  bytes parameters = parameter_pages(usual, 0);
  bytes cache{};
  bytes loading{};
  std::vector<std::uint8_t> addresses{};
  std::uint8_t last = 0;
  std::size_t at = 0;
  unsigned busy = 0;
  bool failed = false;
  bool status = false;
  bool protected_ = false;
  unsigned mistakes = 0;

  explicit onfi_bus(nand_model &c RELOCO_LIFETIMEBOUND) : chip(c) {}

  std::size_t column() const { return addresses.at(0) | std::size_t{addresses.at(1)} << 8; }
  std::uint32_t row(std::size_t from) const {
    return addresses.at(from) | std::uint32_t{addresses.at(from + 1)} << 8 |
           std::uint32_t{addresses.at(from + 2)} << 16;
  }
  void command(std::uint8_t c) noexcept {
    mistakes += busy != 0 && c != 0x70 ? 1U : 0U;
    status = c == 0x70;
    switch (c) {
    case 0x30:
      cache = copy_of(chip.page(row(2)));
      at = column();
      busy = 3;
      break;
    case 0xE0:
      at = column();
      break;
    case 0x10:
      failed = protected_ || !chip.program(row(2), column(), reloco::span<const std::byte>(loading));
      loading.clear();
      busy = 5;
      break;
    case 0xD0:
      failed = protected_ || !chip.erase(row(0) / usual.pages_per_block);
      busy = 9;
      break;
    default:
      break;
    }
    if (c != 0x70 && c != 0xE0) {
      addresses.clear();
      last = c;
    }
    if (c == 0xFF) {
      busy = 4;
    }
  }
  void address(std::uint8_t a) noexcept {
    addresses.push_back(a);
    at = 0;
    if (last == 0xEC) {
      busy = 3;
      cache = parameters;
    }
  }
  void write(reloco::span<const std::byte> data) noexcept {
    mistakes += last != 0x80 ? 1U : 0U;
    for (const std::byte b : data) {
      loading.push_back(b);
    }
  }
  void read(reloco::span<std::byte> out) noexcept {
    if (status) {
      out[0] = static_cast<std::byte>((busy == 0 ? 0x40 : 0) | (failed ? 1 : 0) | (protected_ ? 0 : 0x80));
      busy -= busy != 0 ? 1U : 0U;
      return;
    }
    mistakes += busy != 0 ? 1U : 0U;
    if (last == 0x90) {
      const reloco::string_view id("ONFI");
      for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<std::byte>(id[i]);
      }
      return;
    }
    for (std::byte &b : out) {
      b = at < cache.size() ? cache.at(at) : std::byte{0};
      ++at;
    }
  }
  std::uint64_t now_ms() const noexcept { return clock.now_ms(); }
  void relax() const noexcept {}
};

TEST(OnfiNand, WithCorrectionInSoftware) {
  const test_cell<nand_model> chip(usual);
  chip->mark_factory_bad(3);
  const test_cell<onfi_bus> bus(*chip);
  const test_cell<hw::onfi_nand<onfi_bus>> raw(*bus);
  ASSERT_TRUE(raw->start());
  EXPECT_EQ(raw->geometry().blocks, usual.blocks);
  EXPECT_EQ(raw->geometry().spare_size, usual.spare_size);
  const test_cell<hw::nand_bch<hw::onfi_nand<onfi_bus>, 4>> pages(*raw);
  ASSERT_EQ(pages->geometry().blocks, usual.blocks);
  EXPECT_TRUE(yes(pages->is_bad(3)));
  EXPECT_FALSE(yes(pages->is_bad(4)));

  bytes data(2048);
  bytes got(2048);
  content(1, 1, reloco::span<std::byte>(data));
  ASSERT_TRUE(pages->erase(5));
  ASSERT_TRUE(pages->program(5 * 64, reloco::span<const std::byte>(data)));
  ASSERT_EQ(error_of(pages->read(5 * 64, 0, reloco::span<std::byte>(got))), error{});
  EXPECT_EQ(got, data);
  EXPECT_FALSE(yes(pages->is_bad(5)));
  // Wrong bits, in the data and in the parity.
  chip->flip(5 * 64, 512 * 8 + 77);
  chip->flip(5 * 64, 512 * 8 + 78);
  ASSERT_TRUE(pages->erase(6)); // forgets what was read
  auto r = pages->read(5 * 64, 500, reloco::span<std::byte>(got).first(700));
  ASSERT_TRUE(r);
  EXPECT_FALSE(*r);
  EXPECT_EQ(copy_of(all(got).first(700)), copy_of(all(data).subspan(500, 700)));
  chip->flip(5 * 64, 512 * 8 + 1000);
  chip->flip(5 * 64, (2048 + 64 - 3 * 7) * 8 + 5); // parity of the second 512 bytes
  ASSERT_TRUE(pages->erase(6));
  ASSERT_TRUE(raw->erase(7));
  r = pages->read(5 * 64, 512, reloco::span<std::byte>(got).first(4));
  ASSERT_TRUE(r);
  EXPECT_TRUE(*r); // four of four: time to move it
  chip->flip(5 * 64, 512 * 8 + 2000);
  ASSERT_TRUE(pages->erase(6));
  ASSERT_TRUE(raw->erase(7));
  EXPECT_EQ(error_of(pages->read(5 * 64, 512, reloco::span<std::byte>(got).first(4))), error::bad_message);
  // An erased page, also with a wrong bit.
  chip->flip(6 * 64, 99);
  ASSERT_TRUE(raw->erase(7));
  ASSERT_TRUE(pages->read(6 * 64, 0, reloco::span<std::byte>(got)));
  EXPECT_EQ(got, bytes(2048, std::byte{0xFF}));

  const test_cell<bytes> buffers(std::size_t{3} * 2048);
  const test_cell<hw::nand_disk<hw::nand_bch<hw::onfi_nand<onfi_bus>, 4>>> disk(*pages, all(*buffers));
  ASSERT_TRUE(disk->format());
  history h;
  for (std::uint32_t i = 0; i < 2'500; ++i) {
    ASSERT_TRUE(put(*disk, h, i * 7919 % disk->block_count()));
    // Bits flip all the time, one in a page that was just written.
    const std::uint32_t p = chip->next_random() % static_cast<std::uint32_t>(chip->pages.size());
    if (i % 8 == 0 && chip->pages.at(p) == nand_model::page_state::programmed) {
      chip->flip(p, chip->next_random() % (2048 * 8));
    }
  }
  EXPECT_TRUE(h.matches(*disk));
  h.safe = h.done;
  ASSERT_TRUE(disk->flush());
  EXPECT_EQ(chip->mistakes, 0U);
  EXPECT_EQ(bus->mistakes, 0U);

  bus->protected_ = true;
  EXPECT_EQ(error_of(raw->erase(1)), error::permission_denied);
  EXPECT_EQ(error_of(raw->erase(32)), error::out_of_bounds);
}

TEST(OnfiNand, NoChip) {
  struct empty_bus {
    ticking_env clock{};
    std::byte level{0xFF};
    void command(std::uint8_t) noexcept {}
    void address(std::uint8_t) noexcept {}
    void write(reloco::span<const std::byte>) noexcept {}
    void read(reloco::span<std::byte> out) noexcept { out.fill(level); }
    std::uint64_t now_ms() const noexcept { return clock.now_ms(); }
    void relax() const noexcept {}
  };
  const test_cell<empty_bus> bus;
  const test_cell<hw::onfi_nand<empty_bus>> raw(*bus);
  EXPECT_EQ(error_of(raw->start()), error::not_found);
  EXPECT_EQ(raw->geometry().blocks, 0U);
}

/** An SPI chip that corrects by itself: it knows how many bits are wrong. */
struct RELOCO_OWNER spi_nand_chip {
  nand_model &chip;
  unsigned maker = 0xEF;
  unsigned planes = 0;
  bytes parameters{};
  bytes cache{};
  std::map<std::uint32_t, unsigned> wrong{}; // the status bits of a page
  std::uint8_t protection = 0x38, config = 0x18, status = 0;
  unsigned busy = 0;
  bool enabled = false;
  bool present = true;
  unsigned mistakes = 0;

  spi_nand_chip(nand_model &c RELOCO_LIFETIMEBOUND, unsigned m, unsigned plane_bits)
      : chip(c), maker(m), planes(plane_bits), parameters(parameter_pages(c.is, plane_bits)) {}

  static std::size_t number(reloco::span<const std::byte> c, std::size_t from, std::size_t n) {
    std::size_t v = 0;
    for (std::size_t i = 0; i < n; ++i) {
      v = v << 8 | std::to_integer<std::size_t>(c[from + i]);
    }
    return v;
  }
  void run(const hw::spi_transfer &t) {
    if (!present) {
      t.in.fill(std::byte{0xFF});
      return;
    }
    const auto c = std::to_integer<unsigned>(t.command[0]);
    mistakes += busy != 0 && c != 0x0F && c != 0xFF ? 1U : 0U;
    switch (c) {
    case 0xFF:
      protection = 0x38;
      config = 0x18;
      busy = 5;
      break;
    case 0x9F:
      t.in[0] = static_cast<std::byte>(maker);
      t.in[1] = std::byte{0xAA};
      t.in[2] = std::byte{0x21};
      break;
    case 0x0F:
      switch (number(t.command, 1, 1)) {
      case 0xA0:
        t.in[0] = std::byte{protection};
        break;
      case 0xB0:
        t.in[0] = std::byte{config};
        break;
      default:
        t.in[0] = static_cast<std::byte>(status | (busy != 0 ? 1U : 0U));
        busy -= busy != 0 ? 1U : 0U;
      }
      break;
    case 0x1F:
      (number(t.command, 1, 1) == 0xA0 ? protection : config) = static_cast<std::uint8_t>(number(t.command, 2, 1));
      break;
    case 0x06:
      enabled = true;
      break;
    case 0x13: {
      const auto page = static_cast<std::uint32_t>(number(t.command, 1, 3));
      busy = 3;
      if ((config & 0x40) != 0) {
        mistakes += page != 1 ? 1U : 0U;
        cache = parameters;
        break;
      }
      cache = copy_of(chip.page(page));
      status = static_cast<std::uint8_t>((config & 0x10) != 0 && wrong.count(page) != 0 ? wrong.at(page) << 4 : 0);
      from = page;
      break;
    }
    case 0x03: {
      mistakes += t.command.size() != 4 ? 1U : 0U;
      const std::size_t at = column(number(t.command, 1, 2), from);
      for (std::size_t i = 0; i < t.in.size(); ++i) {
        t.in[i] = at + i < cache.size() ? cache.at(at + i) : std::byte{0};
      }
      break;
    }
    case 0x02:
      mistakes += enabled ? 0U : 1U;
      load_at = number(t.command, 1, 2);
      loading = copy_of(t.out);
      break;
    case 0x10: {
      const auto page = static_cast<std::uint32_t>(number(t.command, 1, 3));
      const std::size_t at = column(load_at, page);
      mistakes += at != 0 && (config & 0x10) != 0 ? 1U : 0U; // a mark must not get a correction
      const bool ok = enabled && protection == 0 && chip.program(page, at, reloco::span<const std::byte>(loading));
      status = ok ? 0 : 0x08;
      enabled = false;
      busy = 4;
      break;
    }
    case 0xD8: {
      const auto page = static_cast<std::uint32_t>(number(t.command, 1, 3));
      const bool ok = enabled && protection == 0 && chip.erase(page / chip.is.pages_per_block);
      for (std::uint32_t i = 0; i < chip.is.pages_per_block; ++i) {
        wrong.erase(page + i);
      }
      status = ok ? 0 : 0x04;
      enabled = false;
      busy = 6;
      break;
    }
    default:
      ++mistakes;
    }
  }
  std::size_t column(std::size_t v, std::uint32_t page) {
    const std::size_t plane = v / (2 * chip.is.page_size);
    mistakes += plane != (page / chip.is.pages_per_block & ((1U << planes) - 1)) ? 1U : 0U;
    return v % (2 * chip.is.page_size);
  }
  std::uint32_t from = 0;
  std::size_t load_at = 0;
  bytes loading{};
};

} // namespace
template <> struct structo::hw::spi_traits<spi_nand_chip> {
  static reloco::result<void> try_transfer(spi_nand_chip &c, const structo::hw::spi_transfer &t) noexcept {
    c.run(t);
    return {};
  }
};
namespace {

void drive_spi(unsigned maker, unsigned planes, unsigned worn, unsigned lost) {
  const test_cell<nand_model> chip(usual);
  chip->mark_factory_bad(9);
  const test_cell<spi_nand_chip> device(*chip, maker, planes);
  const ticking_env env;
  auto probed = hw::spi_nand<ticking_env>::try_probe(hw::spi_ref(*device), env);
  ASSERT_TRUE(probed);
  const test_cell<hw::spi_nand<ticking_env>> flash(*probed);
  EXPECT_EQ(flash->id(), maker << 16 | 0xAA21);
  EXPECT_EQ(flash->geometry().page_size, 2048U);
  EXPECT_EQ(flash->geometry().blocks, 32U);
  EXPECT_TRUE(yes(flash->is_bad(9)));
  const test_cell<bytes> buffers(std::size_t{3} * 2048);
  const test_cell<hw::nand_disk<hw::spi_nand<ticking_env>>> disk(*flash, all(*buffers));
  ASSERT_TRUE(disk->format());
  history h;
  chip->blocks.at(12).fails_to_erase = true;
  for (std::uint32_t i = 0; i < 3'000; ++i) {
    ASSERT_TRUE(put(*disk, h, i * 7919 % disk->block_count()));
    if (i % 100 == 0) {
      device->wrong[chip->next_random() % static_cast<std::uint32_t>(chip->pages.size())] = i % 200 == 0 ? worn : 1;
      ASSERT_TRUE(settle(*disk, h));
    }
  }
  EXPECT_TRUE(h.matches(*disk));
  EXPECT_TRUE(chip->marked(12));
  EXPECT_EQ(chip->mistakes, 0U);
  EXPECT_EQ(device->mistakes, 0U);

  bytes page(2048);
  device->wrong[20] = lost;
  device->wrong[21] = worn;
  device->wrong[22] = 1;
  EXPECT_EQ(error_of(flash->read(20, 0, reloco::span<std::byte>(page))), error::bad_message);
  EXPECT_TRUE(yes(flash->read(21, 0, reloco::span<std::byte>(page))));
  EXPECT_FALSE(yes(flash->read(22, 0, reloco::span<std::byte>(page))));
  EXPECT_EQ(error_of(flash->erase(32)), error::out_of_bounds);
  EXPECT_EQ(error_of(flash->read(32 * 64, 0, reloco::span<std::byte>(page))), error::out_of_bounds);
}
TEST(SpiNand, UsualStatus) { drive_spi(0xEF, 0, 3, 2); }
TEST(SpiNand, PlanesAndThreeStatusBits) { drive_spi(0x2C, 1, 5, 2); }

TEST(SpiNand, Options) {
  const test_cell<nand_model> chip(usual);
  const test_cell<spi_nand_chip> device(*chip, 0xC8U, 0U);
  const ticking_env env;
  device->parameters.clear();
  EXPECT_EQ(error_of(hw::spi_nand<ticking_env>::try_probe(hw::spi_ref(*device), env)), error::unsupported_operation);
  hw::spi_nand_options opts;
  opts.geometry = usual;
  opts.refresh_corrected = true;
  auto flash = hw::spi_nand<ticking_env>::try_probe(hw::spi_ref(*device), env, opts);
  ASSERT_TRUE(flash);
  device->wrong[4] = 1;
  bytes page(16);
  auto &f = *flash;
  EXPECT_TRUE(yes(f.read(4, 0, reloco::span<std::byte>(page))));
  device->present = false;
  EXPECT_FALSE(hw::spi_nand<ticking_env>::try_probe(hw::spi_ref(*device), env));
}

TEST(NandDisk, IsABlockDevice) {
  const test_cell<nand_model> chip(small);
  const test_cell<model_pages> pages(*chip);
  const test_cell<bytes> buffers(3 * small.page_size);
  const test_cell<disk_type> disk(*pages, all(*buffers));
  ASSERT_TRUE(disk->format());
  const hw::block_device_ref dev(*disk);
  EXPECT_EQ(dev.block_size(), 512U);
  EXPECT_EQ(dev.block_count(), disk->block_count());
  EXPECT_FALSE(dev.is_read_only());
  bytes data(5 * 512);
  bytes got(5 * 512);
  content(3, 9, reloco::span<std::byte>(data));
  ASSERT_TRUE(dev.try_write_blocks(17, reloco::span<const std::byte>(data)));
  ASSERT_TRUE(dev.try_flush());
  ASSERT_TRUE(dev.try_read_blocks(17, reloco::span<std::byte>(got)));
  EXPECT_EQ(got, data);
}

} // namespace
