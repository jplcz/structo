// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file spi_nor.hpp
 * @brief `structo::hw::spi_nor<Env>`: SPI NOR flash, as the `Flash` of reloco's `flash_store` and `firmware_slots`, and
 * of `boot/ab_loader.hpp`.
 *
 * @code
 * structo::hw::spi_device device(controller, {0, 0, 25'000'000});
 * RELOCO_ASSIGN_OR_RETURN(auto flash, structo::hw::spi_nor<my_env>::try_probe(structo::hw::spi_ref(device), env));
 * RELOCO_RETURN_IF_ERROR(flash.erase(0));
 * RELOCO_RETURN_IF_ERROR(flash.program(0, data)); // env: now_ms() and relax()
 * @endcode
 *
 * Chips describe themselves (JEDEC SFDP, JESD216): their size, sectors, pages, and how to address more than 16 MiB. For
 * older ones without that, the options tell; what they leave out is taken from the ID, with 64 KiB sectors and 256-byte
 * pages.
 *
 * - Data goes over one line, with the plain read command: most chips take that up to 50 MHz, some up to 33 MHz only.
 * - A chip without commands for 4-byte addresses is switched to them for each call only, so that a boot ROM finds it as
 *   it expects after a reset.
 * - Chips ignore writes to protected sectors, so everything written is read back: `error::io_error` if it differs.
 *   `clear_protection()` turns the protection off.
 * - Not supported: chips with sectors of several sizes (`unsupported_operation`), several dice behind one chip select,
 *   and dual, quad and octal transfers.
 */

#include "spi_ref.hpp"

#include <reloco/array.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/flash_store.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::hw {

struct spi_nor_options {
  /// The sectors to use, of the sizes the chip can erase; 0 for the smallest. Larger ones are faster to erase.
  std::size_t sector_size = 0;
  /// The bytes that are programmed at once, up to 32; for chips whose error correction wants more than one.
  std::size_t program_size = 1;
  bool verify = true; ///< Read back what was written.
  std::uint32_t program_timeout_ms = 100;
  std::uint32_t erase_timeout_ms = 5'000;

  /// For chips without SFDP; what is 0 is guessed.
  std::size_t size = 0;
  std::size_t page_size = 0;
  std::uint8_t erase_command = 0; ///< For `sector_size`.
};

template <typename Env> class RELOCO_POINTER spi_nor {
public:
  /** @brief `not_found` if there is no chip, `bad_message` if what it tells about itself makes no sense. */
  [[nodiscard]] static reloco::result<spi_nor> try_probe(spi_ref spi RELOCO_LIFETIMEBOUND,
                                                         const Env &env RELOCO_LIFETIMEBOUND,
                                                         const spi_nor_options &opts = {}) noexcept {
    spi_nor out(spi, env, opts);
    RELOCO_RETURN_IF_ERROR(out.identify());
    return out;
  }

  [[nodiscard]] reloco::flash_geometry geometry() const noexcept {
    return {sector_size_, size_ / sector_size_, opts_.program_size, std::byte{0xFF}};
  }
  /** @brief The JEDEC ID: the manufacturer in bits 16 to 23, then the type and the capacity. */
  [[nodiscard]] std::uint32_t id() const noexcept { return id_; }
  [[nodiscard]] std::size_t page_size() const noexcept { return page_size_; }
  /** @brief Whether the chip described itself. */
  [[nodiscard]] bool has_sfdp() const noexcept { return sfdp_; }

  [[nodiscard]] reloco::result<void> read(std::size_t at, reloco::span<std::byte> out) noexcept {
    RELOCO_RETURN_IF_ERROR(check(at, out.size()));
    if (out.empty())
      return {};
    return addressed([&]() noexcept { return read_now(at, out); });
  }

  /**
   * @brief Programs erased memory. @p at and the size of @p data are multiples of `geometry().program_size`.
   */
  [[nodiscard]] reloco::result<void> program(std::size_t at, reloco::span<const std::byte> data) noexcept {
    RELOCO_RETURN_IF_ERROR(check(at, data.size()));
    if (at % opts_.program_size != 0 || data.size() % opts_.program_size != 0)
      return reloco::unexpected(error::invalid_argument);
    if (data.empty())
      return {};
    return addressed([&]() noexcept -> reloco::result<void> {
      while (!data.empty()) {
        const std::size_t n = std::min(data.size(), page_size_ - at % page_size_);
        RELOCO_RETURN_IF_ERROR(write_enable());
        const command c = make(program_command_, at);
        RELOCO_RETURN_IF_ERROR(spi_.write(c.view(), data.first(n)));
        RELOCO_RETURN_IF_ERROR(ready(opts_.program_timeout_ms));
        if (opts_.verify)
          RELOCO_RETURN_IF_ERROR(compare(at, n, [&](std::size_t i) noexcept { return data[i]; }));
        at += n;
        data = data.subspan(n);
      }
      return {};
    });
  }

  [[nodiscard]] reloco::result<void> erase(std::size_t sector) noexcept {
    if (sector >= size_ / sector_size_)
      return reloco::unexpected(error::out_of_bounds);
    return addressed([&]() noexcept -> reloco::result<void> {
      const std::size_t at = sector * sector_size_;
      RELOCO_RETURN_IF_ERROR(write_enable());
      const command c = make(erase_command_, at);
      RELOCO_RETURN_IF_ERROR(spi_.write(c.view()));
      RELOCO_RETURN_IF_ERROR(ready(opts_.erase_timeout_ms));
      if (!opts_.verify)
        return {};
      return compare(at, sector_size_, [](std::size_t) noexcept { return std::byte{0xFF}; });
    });
  }

  /**
   * @brief Clears the block protection bits (2 to 5) of the status register, and keeps the others. This writes the
   * register's non-volatile cells, unless they are clear already. On some older chips a write of this register also
   * clears the second one, with the bit that enables quad transfers.
   */
  [[nodiscard]] reloco::result<void> clear_protection() noexcept {
    constexpr unsigned protection = 0x3C;
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t now, status());
    if ((now & protection) == 0)
      return {};
    RELOCO_RETURN_IF_ERROR(write_enable());
    const reloco::array<std::byte, 2> c{std::byte{0x01}, static_cast<std::byte>(now & ~(protection | 3u))};
    RELOCO_RETURN_IF_ERROR(spi_.write(c));
    RELOCO_RETURN_IF_ERROR(ready(opts_.erase_timeout_ms));
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t after, status());
    return (after & protection) == 0 ? reloco::result<void>() : reloco::unexpected(error::permission_denied);
  }

private:
  using error = reloco::error;

  struct command {
    reloco::array<std::byte, 5> bytes{};
    std::size_t size = 0;

    [[nodiscard]] reloco::span<const std::byte> view() const noexcept RELOCO_LIFETIMEBOUND {
      return bytes.as_span().first(size);
    }
  };
  struct erase_type {
    std::size_t size = 0;
    std::uint8_t code = 0;
  };

  spi_nor(spi_ref spi RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND, const spi_nor_options &opts) noexcept
      : spi_(spi), env_(env), opts_(opts) {}

  // ---- commands ----

  [[nodiscard]] command make(std::uint8_t code, std::size_t at) const noexcept {
    command c;
    c.bytes[0] = std::byte{code};
    c.size = 1;
    if (address_bytes_ == 4)
      c.bytes[c.size++] = static_cast<std::byte>((at >> 24) & 0xFF);
    c.bytes[c.size++] = static_cast<std::byte>((at >> 16) & 0xFF);
    c.bytes[c.size++] = static_cast<std::byte>((at >> 8) & 0xFF);
    c.bytes[c.size++] = static_cast<std::byte>(at & 0xFF);
    return c;
  }
  [[nodiscard]] reloco::result<void> send(std::uint8_t code) const noexcept {
    const reloco::array<std::byte, 1> c{std::byte{code}};
    return spi_.write(c);
  }
  [[nodiscard]] reloco::result<std::uint8_t> status() const noexcept {
    const reloco::array<std::byte, 1> c{std::byte{0x05}};
    reloco::array<std::byte, 1> v{};
    RELOCO_RETURN_IF_ERROR(spi_.write_read(c, v));
    return std::to_integer<std::uint8_t>(v[0]);
  }
  [[nodiscard]] reloco::result<void> write_enable() const noexcept {
    RELOCO_RETURN_IF_ERROR(send(0x06));
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t s, status());
    return (s & 2) != 0 ? reloco::result<void>() : reloco::unexpected(error::io_error);
  }
  [[nodiscard]] reloco::result<void> ready(std::uint32_t timeout_ms) const noexcept {
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      const bool late = env_.now_ms() - start > timeout_ms;
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t s, status());
      if ((s & 1) == 0)
        return {};
      if (late)
        return reloco::unexpected(error::timed_out);
      env_.relax();
    }
  }

  /** Runs @p f while the chip takes addresses of the size that `make()` gives it. */
  template <typename F> [[nodiscard]] reloco::result<void> addressed(F &&f) const noexcept {
    if (!switch_mode_)
      return f();
    // Some chips want a write enable first, and the others do not mind.
    RELOCO_RETURN_IF_ERROR(send(0x06));
    RELOCO_RETURN_IF_ERROR(send(0xB7));
    const auto r = f();
    const auto on = send(0x06), back = send(0xE9), off = send(0x04);
    if (!r)
      return r;
    if (!on)
      return on;
    return back ? off : back;
  }

  [[nodiscard]] reloco::result<void> read_now(std::size_t at, reloco::span<std::byte> out) const noexcept {
    const command c = make(read_command_, at);
    return spi_.write_read(c.view(), out);
  }
  template <typename Expected>
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> compare(std::size_t at, std::size_t n,
                                                             const Expected &expected) const noexcept {
    reloco::array<std::byte, 64> now;
    for (std::size_t done = 0; done < n;) {
      const std::size_t step = std::min(n - done, now.size());
      RELOCO_RETURN_IF_ERROR(read_now(at + done, now.as_span().first(step)));
      for (std::size_t i = 0; i < step; ++i)
        if (now[i] != expected(done + i))
          return reloco::unexpected(error::io_error);
      done += step;
    }
    return {};
  }
  [[nodiscard]] reloco::result<void> check(std::size_t at, std::size_t n) const noexcept {
    return at > size_ || n > size_ - at ? reloco::unexpected(error::out_of_bounds) : reloco::result<void>();
  }

  // ---- what the chip is ----

  [[nodiscard]] reloco::result<void> identify() noexcept {
    if (opts_.program_size == 0 || opts_.program_size > 32 || (opts_.program_size & (opts_.program_size - 1)) != 0)
      return reloco::unexpected(error::invalid_argument);
    RELOCO_RETURN_IF_ERROR(send(0xAB)); // wakes it up
    const reloco::array<std::byte, 1> c{std::byte{0x9F}};
    reloco::array<std::byte, 3> id{};
    const std::uint64_t start = env_.now_ms();
    for (;;) { // it does not answer while it is waking up, or busy with what it did before a reset
      const bool late = env_.now_ms() - start > opts_.program_timeout_ms;
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t s, status());
      RELOCO_RETURN_IF_ERROR(spi_.write_read(c, id));
      id_ = std::to_integer<std::uint32_t>(id[0]) << 16 | std::to_integer<std::uint32_t>(id[1]) << 8 |
            std::to_integer<std::uint32_t>(id[2]);
      if (id_ != 0 && id_ != 0xFF'FFFF && (s & 1) == 0)
        break;
      if (s != 0xFF && (s & 1) != 0) {
        RELOCO_RETURN_IF_ERROR(ready(opts_.erase_timeout_ms));
        continue;
      }
      if (late)
        return reloco::unexpected(error::not_found);
      env_.relax();
    }

    RELOCO_RETURN_IF_ERROR(read_sfdp());
    if (!sfdp_)
      RELOCO_RETURN_IF_ERROR(guess());
    const bool fits = page_size_ != 0 && page_size_ % opts_.program_size == 0 && sector_size_ >= page_size_ &&
                      size_ / 2 >= sector_size_ && size_ % sector_size_ == 0;
    return fits ? reloco::result<void>() : reloco::unexpected(error::bad_message);
  }

  [[nodiscard]] reloco::result<void> guess() noexcept {
    size_ = opts_.size;
    if (size_ == 0) { // most chips have its logarithm in their ID
      const std::uint32_t log2 = id_ & 0xFF;
      if (log2 < 0x10 || log2 > 0x19)
        return reloco::unexpected(error::unsupported_operation);
      size_ = std::size_t{1} << log2;
    }
    page_size_ = opts_.page_size != 0 ? opts_.page_size : 256;
    sector_size_ = opts_.sector_size != 0 ? opts_.sector_size : 0x1'0000;
    erase_command_ = opts_.erase_command != 0 ? opts_.erase_command : sector_size_ == 0x1000 ? 0x20 : 0xD8;
    if (size_ > max_3_bytes) {
      address_bytes_ = 4;
      switch_mode_ = true;
    }
    return {};
  }

  /** Reads @p n words, 16 at most, of the description. */
  template <std::size_t N>
  [[nodiscard]] reloco::result<void> sfdp(std::uint32_t at, reloco::array<std::uint32_t, N> &out,
                                          std::size_t n = N) const noexcept {
    static_assert(N <= 16);
    const reloco::array<std::byte, 5> c{std::byte{0x5A}, static_cast<std::byte>((at >> 16) & 0xFF),
                                        static_cast<std::byte>((at >> 8) & 0xFF), static_cast<std::byte>(at & 0xFF),
                                        std::byte{0}};
    reloco::array<std::byte, N * 4> raw{};
    RELOCO_RETURN_IF_ERROR(spi_.write_read(c, raw.as_span().first_chunks(n, 4)));
    for (std::size_t i = 0; i < n; ++i) {
      out[i] = 0;
      for (std::size_t b = 0; b < 4; ++b)
        out[i] |= std::to_integer<std::uint32_t>(raw[4 * i + b]) << (8 * b);
    }
    return {};
  }

  [[nodiscard]] reloco::result<void> read_sfdp() noexcept {
    constexpr std::uint32_t basic = 0xFF00, sector_map = 0xFF81, four_byte = 0xFF84;
    reloco::array<std::uint32_t, 2> head{};
    RELOCO_RETURN_IF_ERROR(sfdp(0, head));
    if (head[0] != 0x5044'4653) // "SFDP"
      return {};
    const std::uint32_t tables = ((head[1] >> 16) & 0xFF) + 1;
    std::uint32_t basic_at = 0, basic_words = 0, four_byte_at = 0;
    for (std::uint32_t i = 0; i < tables; ++i) {
      reloco::array<std::uint32_t, 2> h{};
      RELOCO_RETURN_IF_ERROR(sfdp(8 + 8 * i, h));
      const std::uint32_t which = (h[1] >> 24) << 8 | (h[0] & 0xFF), words = h[0] >> 24, at = h[1] & 0xFF'FFFF;
      if (which == basic && words >= 9 && words >= basic_words) { // the last one is the newest
        basic_at = at;
        basic_words = words;
      } else if (which == four_byte && words >= 2) {
        four_byte_at = at;
      } else if (which == sector_map) {
        return reloco::unexpected(error::unsupported_operation);
      }
    }
    if (basic_words == 0)
      return {};
    return use_sfdp(basic_at, basic_words, four_byte_at);
  }

  [[nodiscard]] reloco::result<void> use_sfdp(std::uint32_t basic_at, std::uint32_t basic_words,
                                              std::uint32_t four_byte_at) noexcept {
    reloco::array<std::uint32_t, 16> w{};
    RELOCO_RETURN_IF_ERROR(sfdp(basic_at, w, std::min<std::size_t>(basic_words, 16)));
    reloco::array<std::uint32_t, 2> four{};
    if (four_byte_at != 0)
      RELOCO_RETURN_IF_ERROR(sfdp(four_byte_at, four));

    // In bits: one less than there are, or, for large chips, the logarithm.
    if ((w[1] >> 31) == 0)
      size_ = static_cast<std::size_t>(w[1] / 8) + 1;
    else if (const std::uint32_t log2 = w[1] & 0x7FFF'FFFF; log2 >= 32 && log2 < 35)
      size_ = std::size_t{1} << (log2 - 3); // 4 GiB and more need longer addresses
    else
      return reloco::unexpected(error::unsupported_operation);
    page_size_ = basic_words >= 11 ? std::size_t{1} << ((w[10] >> 4) & 0xF) : 256;

    const bool large = size_ > max_3_bytes, always_4 = ((w[0] >> 17) & 3) == 2;
    // Read, program, and one erase command at least that take 4 bytes in any mode.
    const bool own_commands = large && !always_4 && (four[0] & 1) != 0 && (four[0] & (1u << 6)) != 0;
    erase_type best = pick_erase(w, four, own_commands);
    if (own_commands && best.size != 0) {
      read_command_ = 0x13;
      program_command_ = 0x12;
    } else {
      best = pick_erase(w, four, false);
      switch_mode_ = large && !always_4;
    }
    address_bytes_ = large || always_4 ? 4 : 3;
    if (best.size == 0)
      return reloco::unexpected(opts_.sector_size != 0 ? error::invalid_argument : error::bad_message);
    sector_size_ = best.size;
    erase_command_ = best.code;
    sfdp_ = true;
    return {};
  }

  /** The erase command for the sectors that were asked for, or for the smallest. */
  [[nodiscard]] erase_type pick_erase(const reloco::array<std::uint32_t, 16> &basic,
                                      const reloco::array<std::uint32_t, 2> &four, bool own_commands) const noexcept {
    erase_type best;
    for (std::uint32_t i = 0; i < 4; ++i) {
      const std::uint32_t word = basic[7 + i / 2] >> (16 * (i % 2)), log2 = word & 0xFF;
      if (log2 == 0 || log2 > 24 || (own_commands && (four[0] & (1u << (9 + i))) == 0))
        continue;
      const std::size_t size = std::size_t{1} << log2;
      if (opts_.sector_size != 0 ? size != opts_.sector_size : best.size != 0 && size >= best.size)
        continue;
      best = {size, static_cast<std::uint8_t>((own_commands ? four[1] >> (8 * i) : word >> 8) & 0xFF)};
    }
    return best;
  }

  static constexpr std::size_t max_3_bytes = std::size_t{1} << 24;

  spi_ref spi_;
  const Env &env_;
  spi_nor_options opts_;
  std::size_t size_ = 0;
  std::size_t sector_size_ = 0;
  std::size_t page_size_ = 0;
  std::uint32_t id_ = 0;
  std::uint8_t address_bytes_ = 3;
  std::uint8_t read_command_ = 0x03;
  std::uint8_t program_command_ = 0x02;
  std::uint8_t erase_command_ = 0xD8;
  bool switch_mode_ = false;
  bool sfdp_ = false;
};

} // namespace structo::hw
