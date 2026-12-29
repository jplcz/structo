// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file nand.hpp
 * @brief What raw NAND flash is made of, and `structo::hw::nand_bch`, which repairs its wrong bits.
 *
 * NAND flash is read and programmed in pages and erased in blocks of many pages. Each page has some spare bytes behind
 * it. Pages of a block are programmed in order, each once until the block is erased. Bits flip by themselves, blocks
 * wear out, and some are bad from the start: their first spare byte is not 0xFF.
 *
 * | Header | |
 * |---|---|
 * | `spi_nand.hpp` | a driver for SPI NAND, which mostly corrects errors itself |
 * | `onfi_nand.hpp` | a driver for chips with a parallel bus; needs `nand_bch` |
 * | `nand.hpp` | `nand_bch`: error correction in software |
 * | `nand_disk.hpp` | a block device that spreads the wear, avoids bad blocks and survives a loss of power |
 *
 * @code
 * structo::hw::onfi_nand<my_bus> chip(bus);
 * RELOCO_RETURN_IF_ERROR(chip.start());
 * structo::hw::nand_bch<structo::hw::onfi_nand<my_bus>, 4> pages(chip);      // 4 bits in each 512 bytes
 * structo::hw::nand_disk disk(pages, buffers);                               // see nand_disk.hpp
 * @endcode
 *
 * A **raw chip** has, all noexcept:
 *
 * @code
 * nand_geometry geometry() const;
 * reloco::result<void> read(std::uint32_t page, std::size_t column, reloco::span<std::byte> out);
 * reloco::result<void> program(std::uint32_t page, std::size_t column, reloco::span<const std::byte> data,
 *                              reloco::span<const std::byte> more);          // `more` comes directly behind `data`
 * reloco::result<void> erase(std::uint32_t block);                           // io_error if the chip could not
 * @endcode
 *
 * where the spare bytes are the columns from `page_size` on. **Corrected pages**, which `nand_disk` needs, have:
 *
 * @code
 * nand_geometry geometry() const;
 * reloco::result<bool> read(std::uint32_t page, std::size_t at, reloco::span<std::byte> out);
 *                                       // true: so many bits were wrong that the page should be written elsewhere;
 *                                       // bad_message: too many
 * reloco::result<void> program(std::uint32_t page, reloco::span<const std::byte> data);       // a whole page
 * reloco::result<void> erase(std::uint32_t block);
 * reloco::result<bool> is_bad(std::uint32_t block);
 * reloco::result<void> mark_bad(std::uint32_t block);
 * @endcode
 */

#include <reloco/array.hpp>
#include <reloco/bch.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::hw {

struct nand_geometry {
  std::size_t page_size{0};
  std::size_t spare_size{0};
  std::uint32_t pages_per_block{0};
  std::uint32_t blocks{0};
};

/**
 * @brief Corrects up to @p Bits wrong bits in each 512 bytes of a raw chip, in software.
 *
 * The parity is at the end of the spare bytes, 13 bits for each corrected one: `Bits` = 4 needs 7 bytes for 512, 8
 * needs 13. The first two spare bytes stay free for the mark of a bad block. Erased pages read as 0xFF, also with
 * a few wrong bits.
 *
 * @tparam Bits As many as the data sheet demands, or more.
 */
template <typename Chip, unsigned Bits> class RELOCO_POINTER nand_bch {
  using code = reloco::bch<13, Bits>;

public:
  static constexpr std::size_t step = 512;
  static constexpr std::size_t max_spare = 256;

  explicit nand_bch(Chip &chip RELOCO_LIFETIMEBOUND) noexcept : chip_(chip) {
    // Parity is stored so that a word of ones, an erased one, is right.
    data_.fill(std::byte{0xFF});
    code::encode(data_.as_span(), ones_.as_span());
    for (std::byte &b : ones_) {
      b = ~b;
    }
  }

  /** @brief That of the chip. No blocks if its pages do not suit: they are multiples of 512, and the parity fits. */
  [[nodiscard]] nand_geometry geometry() const noexcept {
    nand_geometry g = chip_.geometry();
    if (g.page_size == 0 || g.page_size % step != 0 || g.spare_size > max_spare ||
        g.page_size / step * code::parity_size + 2 > g.spare_size) {
      g.blocks = 0;
    }
    return g;
  }

  [[nodiscard]] reloco::result<bool> read(std::uint32_t page, std::size_t at, reloco::span<std::byte> out) noexcept {
    const nand_geometry g = geometry();
    if (g.blocks == 0 || at > g.page_size || out.size() > g.page_size - at) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    bool worn = false;
    while (!out.empty()) {
      const std::size_t index = at / step;
      const std::size_t within = at % step;
      const std::size_t n = std::min(step - within, out.size());
      RELOCO_ASSIGN_OR_RETURN(const std::size_t fixed, load(page, index, g));
      worn = worn || fixed > Bits / 2; // before it is too late
      out.first(n).copy_from(data_.as_span().subspan(within, n));
      at += n;
      out = out.subspan(n);
    }
    return worn;
  }

  [[nodiscard]] reloco::result<void> program(std::uint32_t page, reloco::span<const std::byte> data) noexcept {
    const nand_geometry g = geometry();
    if (g.blocks == 0 || data.size() != g.page_size) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    loaded_ = none;
    const reloco::span<std::byte> spare = spare_.as_span().first(g.spare_size);
    spare.fill(std::byte{0xFF});
    for (std::size_t i = 0; i < g.page_size / step; ++i) {
      const reloco::span<std::byte> parity = spare.subspan(parity_at(i, g), code::parity_size);
      code::encode(data.subspan(i * step, step), parity);
      mask(parity, ones_);
    }
    return chip_.program(page, 0, data, spare);
  }

  [[nodiscard]] reloco::result<void> erase(std::uint32_t block) noexcept {
    loaded_ = none;
    return chip_.erase(block);
  }

  /** @brief Whether the first page of @p block, or the second, has the mark. */
  [[nodiscard]] reloco::result<bool> is_bad(std::uint32_t block) noexcept {
    const nand_geometry g = chip_.geometry();
    for (std::uint32_t i = 0; i < 2 && i < g.pages_per_block; ++i) {
      reloco::array<std::byte, 1> mark{};
      RELOCO_RETURN_IF_ERROR(chip_.read(block * g.pages_per_block + i, g.page_size, mark));
      unsigned ones = 0;
      for (auto v = std::to_integer<unsigned>(mark[0]); v != 0; v >>= 1U) {
        ones += v & 1U;
      }
      if (ones < 5) { // the mark has no error correction
        return true;
      }
    }
    return false;
  }
  [[nodiscard]] reloco::result<void> mark_bad(std::uint32_t block) noexcept {
    loaded_ = none;
    const nand_geometry g = chip_.geometry();
    const reloco::array<std::byte, 2> mark{};
    return chip_.program(block * g.pages_per_block, g.page_size, mark, {});
  }

private:
  [[nodiscard]] static std::size_t parity_at(std::size_t index, const nand_geometry &g) noexcept {
    return g.spare_size - (g.page_size / step - index) * code::parity_size;
  }
  using parity_type = reloco::array<std::byte, code::parity_size>;
  static void mask(reloco::span<std::byte> parity, const parity_type &ones) noexcept {
    for (std::size_t i = 0; i < parity.size(); ++i) {
      parity[i] ^= ones[i];
    }
  }
  /** @brief Reads and corrects the 512 bytes @p index of a page: how many bits were wrong. */
  RELOCO_NOINLINE reloco::result<std::size_t> load(std::uint32_t page, std::size_t index,
                                                   const nand_geometry &g) noexcept {
    const std::uint64_t wanted = std::uint64_t{page} << 32U | index;
    if (loaded_ == wanted) {
      return fixed_;
    }
    loaded_ = none;
    RELOCO_RETURN_IF_ERROR(chip_.read(page, index * step, data_.as_span()));
    RELOCO_RETURN_IF_ERROR(chip_.read(page, g.page_size + parity_at(index, g), parity_.as_span()));
    mask(parity_, ones_);
    RELOCO_ASSIGN_OR_RETURN(fixed_, code::decode(data_, parity_));
    loaded_ = wanted;
    return fixed_;
  }

  static constexpr std::uint64_t none = ~std::uint64_t{0};

  Chip &chip_;
  std::uint64_t loaded_{none}; // what `data_` has: a page and which 512 bytes of it
  std::size_t fixed_{0};       // how many bits were wrong there
  reloco::array<std::byte, code::parity_size> ones_{};
  reloco::array<std::byte, step> data_{};
  reloco::array<std::byte, code::parity_size> parity_{};
  reloco::array<std::byte, max_spare> spare_{};
};

namespace detail {
/** @brief The part of the ONFI parameter page that the drivers need. */
struct onfi_parameters {
  nand_geometry geometry{};
  std::uint32_t address_cycles{0}; // of the row in the low 4 bits, of the column in the high ones
  std::uint32_t plane_bits{0};
};
/** @brief Reads the 256 bytes of a parameter page in pieces of `piece`, in order. */
class onfi_parser {
public:
  static constexpr std::size_t piece = 32;

  void add(const reloco::array<std::byte, piece> &bytes) noexcept {
    for (const std::byte b : bytes) {
      const auto v = std::to_integer<std::uint32_t>(b);
      if (at_ < 254) {
        crc_ ^= v << 8U;
        for (int bit = 0; bit < 8; ++bit) {
          crc_ = (crc_ << 1U ^ ((crc_ & 0x8000U) != 0 ? 0x8005U : 0U)) & 0xFFFFU;
        }
      }
      take(at_, 0, 4, signature_, v);
      take(at_, 80, 4, page_size_, v);
      take(at_, 84, 2, spare_size_, v);
      take(at_, 92, 4, out_.geometry.pages_per_block, v);
      take(at_, 96, 4, out_.geometry.blocks, v);
      take(at_, 101, 1, out_.address_cycles, v);
      take(at_, 113, 1, out_.plane_bits, v);
      take(at_, 254, 2, sum_, v);
      ++at_;
    }
  }
  /** @brief `bad_message` if it was not a parameter page with a right checksum. */
  [[nodiscard]] reloco::result<onfi_parameters> finish() const noexcept {
    if (at_ != 256 || signature_ != 0x49464E4FU || crc_ != sum_) { // "ONFI"
      return reloco::unexpected(reloco::error::bad_message);
    }
    onfi_parameters out = out_;
    out.geometry.page_size = page_size_;
    out.geometry.spare_size = spare_size_;
    out.plane_bits &= 0xFU;
    return out;
  }

private:
  /** @brief The number of @p n bytes from @p first on, if the byte @p v belongs to it. */
  static void take(std::size_t at, std::size_t first, std::size_t n, std::uint32_t &to, std::uint32_t v) noexcept {
    if (at >= first && at - first < n) {
      to |= v << (8U * (at - first));
    }
  }

  onfi_parameters out_{};
  std::size_t at_{0};
  std::uint32_t crc_{0x4F4E};
  std::uint32_t signature_{0};
  std::uint32_t page_size_{0};
  std::uint32_t spare_size_{0};
  std::uint32_t sum_{0};
};
/** @brief Whether the numbers fit the 24 bits of a row address. */
[[nodiscard]] constexpr bool usable(const nand_geometry &g) noexcept {
  return g.page_size >= 512 && g.page_size <= 16384 && (g.page_size & (g.page_size - 1)) == 0 && g.spare_size != 0 &&
         g.spare_size <= g.page_size && g.pages_per_block != 0 && g.pages_per_block <= 1024 && g.blocks != 0 &&
         g.blocks <= 0x1000000U / g.pages_per_block;
}
} // namespace detail

} // namespace structo::hw
