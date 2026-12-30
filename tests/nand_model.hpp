// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// NAND flash as the tests see it: it notes everything that real chips forbid, and fails as they do.

#include <structo/hw/nand.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <vector>

struct RELOCO_OWNER nand_model {
  struct block_state {
    std::uint32_t next = 0; // the first page that may be programmed
    unsigned erases = 0;
    unsigned programs_until_failure = ~0U;
    bool fails_to_erase = false;
  };
  enum class page_state : std::uint8_t { erased, programmed, torn };

  structo::hw::nand_geometry is{};
  std::vector<std::byte> memory{};
  std::vector<page_state> pages{};
  std::vector<std::size_t> whole{}; // how much of a torn page can be read
  std::vector<block_state> blocks{};
  std::uint64_t steps_left = ~std::uint64_t{0}; // until power is lost
  bool dead = false;
  std::uint32_t random = 1;
  unsigned mistakes = 0;
  std::vector<std::uint32_t> worn{}; // pages that are read with many wrong bits

  explicit nand_model(const structo::hw::nand_geometry &g)
      : is(g), memory(std::size_t{g.blocks} * g.pages_per_block * (g.page_size + g.spare_size), std::byte{0xFF}),
        pages(std::size_t{g.blocks} * g.pages_per_block, page_state::erased), whole(pages.size(), 0), blocks(g.blocks) {
  }

  std::uint32_t next_random() {
    random = random * 1664525U + 1013904223U;
    return random >> 8U;
  }
  reloco::span<std::byte> page(std::uint32_t n) RELOCO_LIFETIMEBOUND {
    const std::size_t size = reloco::saturating_sum(is.page_size, is.spare_size);
    return reloco::span<std::byte>(memory).nth_chunk(n, size);
  }
  std::size_t mark_of(std::uint32_t block) const {
    return std::size_t{block} * is.pages_per_block * (is.page_size + is.spare_size) + is.page_size;
  }
  void mark_factory_bad(std::uint32_t block) { memory.at(mark_of(block)) = std::byte{0}; }
  bool marked(std::uint32_t block) const { return memory.at(mark_of(block)) == std::byte{0}; }
  void flip(std::uint32_t n, std::size_t bit) {
    memory.at(n * (is.page_size + is.spare_size) + bit / 8) ^= std::byte{1} << (bit % 8);
  }

  /** Whether power was lost in this step. */
  bool cut() {
    dead = dead || steps_left == 0;
    if (!dead) {
      --steps_left;
    }
    return dead;
  }
  bool program(std::uint32_t n, std::size_t column, reloco::span<const std::byte> data,
               reloco::span<const std::byte> more = {}) {
    if (dead) {
      return false;
    }
    const bool mark = column == is.page_size && data.size() <= 2;
    const std::uint32_t block = n / is.pages_per_block;
    const std::uint32_t in_block = n % is.pages_per_block;
    if (!mark) {
      mistakes += in_block < blocks.at(block).next || pages.at(n) != page_state::erased ? 1U : 0U;
      blocks.at(block).next = in_block + 1;
    }
    const bool lost = cut();
    const unsigned left = blocks.at(block).programs_until_failure;
    const bool fails = !mark && left == 0;
    if (left != 0 && left != ~0U) {
      blocks.at(block).programs_until_failure = left - 1;
    }
    const std::size_t share = lost || fails ? next_random() % 5 : 4; // quarters that were done
    const std::size_t size = data.size() + more.size();
    const std::size_t from = n * (is.page_size + is.spare_size) + column;
    for (std::size_t i = 0; i < size * share / 4; ++i) {
      memory.at(from + i) &= i < data.size() ? data[i] : more[i - data.size()];
    }
    if (!mark) {
      pages.at(n) = share == 4 ? page_state::programmed : page_state::torn;
      whole.at(n) = size * share / 4;
    }
    return !lost && !fails;
  }
  bool erase(std::uint32_t block) {
    if (dead) {
      return false;
    }
    mistakes += marked(block) ? 1U : 0U;
    const bool lost = cut();
    if (blocks.at(block).fails_to_erase) {
      return false;
    }
    const std::uint32_t n = lost ? next_random() % (is.pages_per_block + 1) : is.pages_per_block;
    for (std::uint32_t i = 0; i < n; ++i) {
      page(block * is.pages_per_block + i).fill(std::byte{0xFF});
      pages.at(std::size_t{block} * is.pages_per_block + i) = page_state::erased;
    }
    blocks.at(block).next = lost ? is.pages_per_block : 0;
    ++blocks.at(block).erases;
    std::vector<std::uint32_t> left;
    for (const std::uint32_t w : worn) {
      if (w / is.pages_per_block != block) {
        left.push_back(w);
      }
    }
    worn = left;
    return !lost;
  }
};

/** Pages that are right or lost, without error correction. */
struct RELOCO_POINTER model_pages {
  nand_model &chip;

  explicit model_pages(nand_model &c RELOCO_LIFETIMEBOUND) : chip(c) {}

  structo::hw::nand_geometry geometry() const noexcept { return chip.is; }
  reloco::result<bool> read(std::uint32_t page, std::size_t at, reloco::span<std::byte> out) noexcept {
    if (chip.dead) {
      return reloco::unexpected(reloco::error::io_error);
    }
    if (chip.pages.at(page) == nand_model::page_state::torn &&
        reloco::saturating_sum(at, out.size()) > chip.whole.at(page)) {
      return reloco::unexpected(reloco::error::bad_message);
    }
    out.copy_from(chip.page(page).subspan(at, out.size()));
    bool old = false;
    for (const std::uint32_t w : chip.worn) {
      old = old || w == page;
    }
    return old;
  }
  static reloco::result<void> say(bool ok) noexcept {
    return ok ? reloco::result<void>() : reloco::unexpected(reloco::error::io_error);
  }
  reloco::result<void> program(std::uint32_t page, reloco::span<const std::byte> data) noexcept {
    return say(chip.program(page, 0, data));
  }
  reloco::result<void> erase(std::uint32_t block) noexcept { return say(chip.erase(block)); }
  reloco::result<bool> is_bad(std::uint32_t block) noexcept { return chip.marked(block); }
  reloco::result<void> mark_bad(std::uint32_t block) noexcept {
    const reloco::array<std::byte, 1> mark{};
    return say(chip.program(block * chip.is.pages_per_block, chip.is.page_size, mark));
  }
};
