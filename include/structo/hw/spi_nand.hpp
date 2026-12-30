// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file spi_nand.hpp
 * @brief `structo::hw::spi_nand<Env>`: SPI NAND flash whose chip corrects wrong bits itself; for `nand_disk`.
 *
 * @code
 * structo::hw::spi_device device(controller, {0, 0, 50'000'000});
 * RELOCO_ASSIGN_OR_RETURN(auto chip, structo::hw::spi_nand<my_env>::try_probe(structo::hw::spi_ref(device), env));
 * structo::hw::nand_disk disk(chip, buffers);                       // env: now_ms() and relax()
 * @endcode
 *
 * - The sizes come from the chip's parameter page (ONFI). `spi_nand_options::geometry` is for chips without one.
 * - How many bits were wrong is told differently by each maker. The usual two bits are understood, and the three of
 *   Micron (`nand_ecc_status::three_bits`, taken by itself for its chips). Where the chip corrects a single bit only,
 * set `refresh_corrected`, so that `nand_disk` moves such data before a second one goes wrong.
 * - Protection of all blocks, which chips turn on by themselves at power-on, is turned off.
 * - Data goes over one line. Not supported: a second die, and chips that leave the correction to the host.
 */

#include <structo/hw/nand.hpp>
#include <structo/hw/spi_ref.hpp>

#include <reloco/array.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

enum class nand_ecc_status : std::uint8_t {
  by_maker,   ///< `three_bits` for Micron, `two_bits` for others.
  two_bits,   ///< 0: right, 1: corrected, 2: lost, 3: corrected, but nearly lost.
  three_bits, ///< 0: right, 1: corrected, 2: lost, 3 and 5: corrected, but nearly lost.
};

struct spi_nand_options {
  nand_geometry geometry{}; ///< For chips without a parameter page.
  unsigned plane_bits = 0;  ///< With `geometry`: how many bits of the block number go into column addresses.
  nand_ecc_status ecc = nand_ecc_status::by_maker;
  bool refresh_corrected = false; ///< Any corrected bit is reason to write the data elsewhere.
  std::uint32_t read_timeout_ms = 10;
  std::uint32_t program_timeout_ms = 20;
  std::uint32_t erase_timeout_ms = 100;
};

template <typename Env> class RELOCO_POINTER spi_nand {
  using error = reloco::error;
  template <typename T> using result = reloco::result<T>;

public:
  /** @brief Resets the chip and asks it for its sizes. `not_found` if there is none, `unsupported_operation` if it does
   * not tell them. */
  [[nodiscard]] static result<spi_nand> try_probe(spi_ref spi RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND,
                                                  const spi_nand_options &opts = {}) noexcept {
    spi_nand out(spi, env, opts);
    RELOCO_RETURN_IF_ERROR(out.start());
    return out;
  }

  [[nodiscard]] nand_geometry geometry() const noexcept { return geometry_; }
  /** @brief The maker in bits 16 to 23, then two bytes of its own. */
  [[nodiscard]] std::uint32_t id() const noexcept { return id_; }

  /** @brief See `nand.hpp`. A page stays in the chip, so more reads of the same one are fast. */
  [[nodiscard]] result<bool> read(std::uint32_t page, std::size_t at, reloco::span<std::byte> out) noexcept {
    RELOCO_RETURN_IF_ERROR(load(page));
    if (lost_) {
      return reloco::unexpected(error::bad_message);
    }
    RELOCO_RETURN_IF_ERROR(from_cache(page, at, out));
    return worn_;
  }
  [[nodiscard]] result<void> program(std::uint32_t page, reloco::span<const std::byte> data) noexcept {
    return data.size() == geometry_.page_size ? program_at(page, 0, data) : reloco::unexpected(error::invalid_argument);
  }
  [[nodiscard]] result<void> erase(std::uint32_t block) noexcept {
    if (block >= geometry_.blocks) {
      return reloco::unexpected(error::out_of_bounds);
    }
    loaded_ = none;
    RELOCO_RETURN_IF_ERROR(send(0x06));
    RELOCO_RETURN_IF_ERROR(row(0xD8, block * geometry_.pages_per_block));
    return finish(opts_.erase_timeout_ms, 0x04);
  }
  /** @brief Whether the first page of @p block, or the second, has the mark. */
  [[nodiscard]] result<bool> is_bad(std::uint32_t block) noexcept {
    for (std::uint32_t i = 0; i < 2 && i < geometry_.pages_per_block; ++i) {
      const std::uint32_t page = block * geometry_.pages_per_block + i;
      reloco::array<std::byte, 1> mark{};
      RELOCO_RETURN_IF_ERROR(load(page));
      RELOCO_RETURN_IF_ERROR(from_cache(page, geometry_.page_size, mark));
      unsigned ones = 0;
      for (auto v = std::to_integer<unsigned>(mark[0]); v != 0; v >>= 1U) {
        ones += v & 1U;
      }
      if (ones < 5) { // the mark may have wrong bits itself
        return true;
      }
    }
    return false;
  }
  [[nodiscard]] result<void> mark_bad(std::uint32_t block) noexcept {
    // The chip must not add its correction to a page that may have one already.
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t before, feature(config_register));
    RELOCO_RETURN_IF_ERROR(set_feature(config_register, before & ~ecc_on));
    const reloco::array<std::byte, 2> mark{};
    const auto done = program_at(block * geometry_.pages_per_block, geometry_.page_size, mark);
    RELOCO_RETURN_IF_ERROR(set_feature(config_register, before));
    return done;
  }

private:
  static constexpr std::uint32_t none = 0xFFFFFFFFU;
  static constexpr std::uint8_t protection_register = 0xA0;
  static constexpr std::uint8_t config_register = 0xB0;
  static constexpr std::uint8_t status_register = 0xC0;
  static constexpr unsigned ecc_on = 0x10;
  static constexpr unsigned otp_on = 0x40; // pages are those with parameters
  static constexpr unsigned micron = 0x2C;

  spi_nand(spi_ref spi RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND, const spi_nand_options &opts) noexcept
      : spi_(spi), env_(env), opts_(opts) {}

  [[nodiscard]] result<void> start() noexcept {
    RELOCO_RETURN_IF_ERROR(send(0xFF));
    // While it starts, it may answer nothing, which reads as ones or zeros.
    RELOCO_RETURN_IF_ERROR(finish(opts_.erase_timeout_ms, 0));
    const reloco::array<std::byte, 2> command{std::byte{0x9F}};
    reloco::array<std::byte, 3> id{};
    RELOCO_RETURN_IF_ERROR(spi_.write_read(command, id));
    id_ = std::to_integer<std::uint32_t>(id[0]) << 16U | std::to_integer<std::uint32_t>(id[1]) << 8U |
          std::to_integer<std::uint32_t>(id[2]);
    const std::uint32_t maker = id_ >> 16U;
    if (maker == 0 || maker == 0xFF) {
      return reloco::unexpected(error::not_found);
    }
    if (opts_.ecc == nand_ecc_status::by_maker) {
      opts_.ecc = maker == micron ? nand_ecc_status::three_bits : nand_ecc_status::two_bits;
    }
    if (opts_.geometry.blocks != 0) {
      geometry_ = opts_.geometry;
    } else {
      RELOCO_RETURN_IF_ERROR(read_parameters());
      if (maker != micron) {
        opts_.plane_bits = 0; // others have planes too, but do not want to know
      }
    }
    if (!detail::usable(geometry_) || opts_.plane_bits > 2) {
      return reloco::unexpected(error::unsupported_operation);
    }
    RELOCO_RETURN_IF_ERROR(set_feature(protection_register, 0));
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t config, feature(config_register));
    return set_feature(config_register, (config | ecc_on) & ~otp_on);
  }

  /** @brief The parameter page is page 1 of those for special use, several times. */
  RELOCO_NOINLINE result<void> read_parameters() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t before, feature(config_register));
    RELOCO_RETURN_IF_ERROR(set_feature(config_register, before | otp_on));
    auto r = find_parameters();
    RELOCO_RETURN_IF_ERROR(set_feature(config_register, before & ~otp_on));
    return r;
  }
  [[nodiscard]] result<void> find_parameters() noexcept {
    RELOCO_RETURN_IF_ERROR(row(0x13, 1));
    RELOCO_RETURN_IF_ERROR(finish(opts_.read_timeout_ms, 0));
    for (std::size_t at = 0; at < 3 * std::size_t{256};) {
      detail::onfi_parser parser;
      do {
        reloco::array<std::byte, detail::onfi_parser::piece> piece{};
        const reloco::array<std::byte, 4> command = column(0x03, at);
        RELOCO_RETURN_IF_ERROR(spi_.write_read(command, piece));
        parser.add(piece);
        at += piece.size();
      } while (at % 256 != 0);
      if (const auto p = parser.finish(); p) {
        geometry_ = p->geometry;
        opts_.plane_bits = p->plane_bits;
        return {};
      }
    }
    return reloco::unexpected(error::unsupported_operation);
  }

  /** @brief Has the chip fetch @p page, unless it is there already. */
  [[nodiscard]] result<void> load(std::uint32_t page) noexcept {
    if (page >= reloco::saturating_product(geometry_.blocks, geometry_.pages_per_block)) {
      return reloco::unexpected(error::out_of_bounds);
    }
    if (loaded_ == page) {
      return {};
    }
    loaded_ = none;
    RELOCO_RETURN_IF_ERROR(row(0x13, page));
    RELOCO_RETURN_IF_ERROR(finish(opts_.read_timeout_ms, 0));
    const unsigned wrong = opts_.ecc == nand_ecc_status::three_bits ? status_ >> 4U & 7U : status_ >> 4U & 3U;
    lost_ = wrong == 2 || wrong == 4 || wrong > 5;
    worn_ = wrong == 3 || wrong == 5 || (wrong == 1 && opts_.refresh_corrected);
    loaded_ = page;
    return {};
  }
  [[nodiscard]] result<void> from_cache(std::uint32_t page, std::size_t at, reloco::span<std::byte> out) noexcept {
    const std::size_t all = reloco::saturating_sum(geometry_.page_size, geometry_.spare_size);
    if (at > all || out.size() > all - at) {
      return reloco::unexpected(error::out_of_bounds);
    }
    if (out.empty()) {
      return {};
    }
    const reloco::array<std::byte, 4> command = column(0x03, at | plane(page));
    return spi_.write_read(command, out);
  }
  [[nodiscard]] result<void> program_at(std::uint32_t page, std::size_t at,
                                        reloco::span<const std::byte> data) noexcept {
    if (page >= reloco::saturating_product(geometry_.blocks, geometry_.pages_per_block)) {
      return reloco::unexpected(error::out_of_bounds);
    }
    loaded_ = none; // the data goes to where a page would be
    RELOCO_RETURN_IF_ERROR(send(0x06));
    const reloco::array<std::byte, 4> command = column(0x02, at | plane(page)); // sets the rest to ones
    RELOCO_RETURN_IF_ERROR(spi_.write(command.as_span().first(3), data));
    RELOCO_RETURN_IF_ERROR(row(0x10, page));
    return finish(opts_.program_timeout_ms, 0x08);
  }
  /** @brief The bits of the block number that select a plane, behind those of the column. */
  [[nodiscard]] std::size_t plane(std::uint32_t page) const noexcept {
    const std::size_t block = page / geometry_.pages_per_block;
    return (block & ((std::size_t{1} << opts_.plane_bits) - 1)) * 2 * geometry_.page_size;
  }

  [[nodiscard]] static reloco::array<std::byte, 4> column(std::uint8_t command, std::size_t at) noexcept {
    return {std::byte{command}, static_cast<std::byte>(at >> 8U & 0xFFU), static_cast<std::byte>(at & 0xFFU),
            std::byte{0}};
  }
  [[nodiscard]] result<void> row(std::uint8_t command, std::uint32_t page) const noexcept {
    const reloco::array<std::byte, 4> c{std::byte{command}, static_cast<std::byte>(page >> 16U & 0xFFU),
                                        static_cast<std::byte>(page >> 8U & 0xFFU),
                                        static_cast<std::byte>(page & 0xFFU)};
    return spi_.write(c);
  }
  [[nodiscard]] result<void> send(std::uint8_t command) const noexcept {
    const reloco::array<std::byte, 1> c{std::byte{command}};
    return spi_.write(c);
  }
  [[nodiscard]] result<std::uint8_t> feature(std::uint8_t which) const noexcept {
    const reloco::array<std::byte, 2> c{std::byte{0x0F}, std::byte{which}};
    reloco::array<std::byte, 1> v{};
    RELOCO_RETURN_IF_ERROR(spi_.write_read(c, v));
    return std::to_integer<std::uint8_t>(v[0]);
  }
  [[nodiscard]] result<void> set_feature(std::uint8_t which, unsigned v) const noexcept {
    const reloco::array<std::byte, 3> c{std::byte{0x1F}, std::byte{which}, static_cast<std::byte>(v & 0xFFU)};
    return spi_.write(c);
  }
  /** @brief Waits until the chip is ready; `io_error` if one of the bits @p failed says so. */
  [[nodiscard]] result<void> finish(std::uint32_t timeout_ms, unsigned failed) noexcept {
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      const bool late = env_.now_ms() - start > timeout_ms;
      RELOCO_ASSIGN_OR_RETURN(status_, feature(status_register));
      if ((status_ & 1U) == 0) {
        return (status_ & failed) == 0 ? result<void>() : reloco::unexpected(error::io_error);
      }
      if (late) {
        return reloco::unexpected(error::timed_out);
      }
      env_.relax();
    }
  }

  spi_ref spi_;
  const Env &env_;
  spi_nand_options opts_;
  nand_geometry geometry_{};
  std::uint32_t id_{0};
  std::uint32_t loaded_{none}; // the page the chip has at hand
  bool lost_{false};
  bool worn_{false};
  std::uint8_t status_{0};
};

} // namespace structo::hw
