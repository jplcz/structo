// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file cfi_flash.hpp
 * @brief `structo::hw::cfi_flash<Env>`: parallel NOR flash that describes itself (JEDEC CFI), of Intel's and AMD's
 * kind, as the `Flash` of reloco's `flash_store` and `firmware_slots`, and of `boot/ab_loader.hpp`.
 *
 * @code
 * struct my_env {
 *   std::uint64_t now_ms() const noexcept; // any monotonic millisecond clock
 *   void relax() const noexcept;           // while polling
 * };
 *
 * // The devicetree's cfi-flash node has the address and the bank-width: how many bytes the bus is wide.
 * RELOCO_ASSIGN_OR_RETURN(auto flash, structo::hw::cfi_flash<my_env>::try_probe(regs, 4, env));
 * RELOCO_RETURN_IF_ERROR(flash.erase(0));
 * RELOCO_RETURN_IF_ERROR(flash.program(0, data));
 * @endcode
 *
 * Several chips side by side on the bus are found by themselves and used as one.
 *
 * - The registers must be mapped uncached, as device memory.
 * - While a chip erases or programs, nothing can be read from it: neither the code that does this nor an interrupt
 *   handler may run from it, on any CPU.
 * - Locked blocks are unlocked when they are written.
 * - Chips with sectors of several sizes show only the region with the most of them; `offset()` tells where it begins.
 * - Not supported: 16-bit chips on an 8-bit bus, and big-endian CPUs.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/flash_store.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/io_address.hpp>
#include <structo/io_space_ref.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::hw {

struct cfi_flash_options {
  std::uint32_t program_timeout_ms = 100; ///< For one word or buffer.
  std::uint32_t erase_timeout_ms = 20'000;
  /// The bytes that are programmed at once, up to 32; for chips whose error correction wants more than the bus has.
  std::size_t program_size = 0;
};

template <typename Env, typename Space = device_io_space> class RELOCO_POINTER cfi_flash {
public:
  /**
   * @brief Looks for chips at the beginning of @p regs, on a bus of @p bank_width bytes: 1, 2 or 4. `not_found` if
   * there are none.
   */
  [[nodiscard]] static reloco::result<cfi_flash> try_probe(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND,
                                                           unsigned bank_width, const Env &env RELOCO_LIFETIMEBOUND,
                                                           const cfi_flash_options &opts = {}) noexcept {
    cfi_flash out(regs, bank_width, env, opts);
    RELOCO_RETURN_IF_ERROR(out.identify());
    return out;
  }

  [[nodiscard]] reloco::flash_geometry geometry() const noexcept {
    return {sector_size_, sector_count_, program_size_, std::byte{0xFF}};
  }
  /** @brief Where in the chip the first sector is. */
  [[nodiscard]] std::size_t offset() const noexcept { return offset_; }
  /** @brief How many chips are side by side. */
  [[nodiscard]] unsigned chips() const noexcept { return width_ / chip_width_; }

  [[nodiscard]] reloco::result<void> read(std::size_t at, reloco::span<std::byte> out) noexcept {
    RELOCO_RETURN_IF_ERROR(check(at, out.size()));
    std::size_t done = 0;
    while (done < out.size()) {
      const std::size_t skip = (at + done) % width_;
      RELOCO_ASSIGN_OR_RETURN(std::uint32_t word, get(offset_ + at + done - skip));
      word >>= 8 * skip;
      for (std::size_t i = skip; i < width_ && done < out.size(); ++i, ++done, word >>= 8)
        out[done] = static_cast<std::byte>(word & 0xFF);
    }
    return {};
  }

  /** @brief @p at and the size of @p data are multiples of `geometry().program_size`. */
  [[nodiscard]] reloco::result<void> program(std::size_t at, reloco::span<const std::byte> data) noexcept {
    RELOCO_RETURN_IF_ERROR(check(at, data.size()));
    if (at % program_size_ != 0 || data.size() % program_size_ != 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    while (!data.empty()) {
      const std::size_t n = std::min(data.size(), buffer_ - at % buffer_);
      RELOCO_RETURN_IF_ERROR(with_unlock(at, [&]() noexcept {
        return intel_ ? intel_program(offset_ + at, data.first(n)) : amd_program(offset_ + at, data.first(n));
      }));
      at += n;
      data = data.subspan(n);
    }
    return {};
  }

  [[nodiscard]] reloco::result<void> erase(std::size_t sector) noexcept {
    if (sector >= sector_count_)
      return reloco::unexpected(reloco::error::out_of_bounds);
    const std::size_t at = sector * sector_size_;
    return with_unlock(at, [&]() noexcept { return intel_ ? intel_erase(offset_ + at) : amd_erase(offset_ + at); });
  }

private:
  using error = reloco::error;

  cfi_flash(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, unsigned bank_width, const Env &env RELOCO_LIFETIMEBOUND,
            const cfi_flash_options &opts) noexcept
      : regs_(regs), env_(env), opts_(opts), width_(bank_width) {}

  // ---- the bus ----

  [[nodiscard]] reloco::result<std::uint32_t> get(std::size_t at) const noexcept {
    if (width_ == 4)
      return regs_.read(io_address<std::uint32_t, Space>{at});
    if (width_ == 2) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint16_t v, regs_.read(io_address<std::uint16_t, Space>{at}));
      return std::uint32_t{v};
    }
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t v, regs_.read(io_address<std::uint8_t, Space>{at}));
    return std::uint32_t{v};
  }
  [[nodiscard]] reloco::result<void> put(std::size_t at, std::uint32_t v) const noexcept {
    if (width_ == 4)
      return regs_.write(io_address<std::uint32_t, Space>{at}, v);
    if (width_ == 2)
      return regs_.write(io_address<std::uint16_t, Space>{at}, static_cast<std::uint16_t>(v));
    return regs_.write(io_address<std::uint8_t, Space>{at}, static_cast<std::uint8_t>(v));
  }
  /** @p v on the lines of every chip. */
  [[nodiscard]] std::uint32_t each(std::uint32_t v) const noexcept {
    std::uint32_t out = 0;
    for (unsigned at = 0; at < width_; at += chip_width_)
      out |= v << (8 * at);
    return out;
  }
  [[nodiscard]] reloco::result<void> command(std::size_t at, std::uint32_t v) const noexcept {
    return put(at, each(v));
  }
  [[nodiscard]] std::uint32_t ones() const noexcept { return ~std::uint32_t{0} >> (32 - 8 * width_); }
  [[nodiscard]] static std::uint32_t word_of(reloco::span<const std::byte> bytes) noexcept {
    std::uint32_t v = 0;
    for (std::size_t i = bytes.size(); i-- != 0;)
      v = (v << 8) | std::to_integer<std::uint32_t>(bytes[i]);
    return v;
  }
  [[nodiscard]] reloco::result<void> check(std::size_t at, std::size_t size) const noexcept {
    const std::size_t all = sector_count_ * sector_size_;
    return at > all || size > all - at ? reloco::unexpected(error::out_of_bounds) : reloco::result<void>();
  }

  // ---- what is there ----

  /** Byte @p n of the first chip's description. */
  [[nodiscard]] reloco::result<std::uint32_t> query(std::size_t n) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, get(n * width_));
    return v & 0xFF;
  }
  [[nodiscard]] reloco::result<std::uint32_t> query16(std::size_t n) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t low, query(n));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t high, query(n + 1));
    return low | (high << 8);
  }
  /** Back to reading memory, whichever kind the chips are. */
  [[nodiscard]] reloco::result<void> read_array() const noexcept {
    RELOCO_RETURN_IF_ERROR(command(0, 0xF0));
    return command(0, 0xFF);
  }

  [[nodiscard]] reloco::result<void> identify() noexcept {
    if (width_ != 1 && width_ != 2 && width_ != 4)
      return reloco::unexpected(error::invalid_argument);
    // The narrowest first: wider chips ignore the other lines, and do not answer on them.
    for (chip_width_ = 1; chip_width_ <= width_; chip_width_ *= 2) {
      RELOCO_RETURN_IF_ERROR(read_array());
      RELOCO_RETURN_IF_ERROR(command(std::size_t{0x55} * width_, 0x98));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t q, get(std::size_t{0x10} * width_));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t r, get(std::size_t{0x11} * width_));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t y, get(std::size_t{0x12} * width_));
      if (q == each('Q') && r == each('R') && y == each('Y')) {
        const auto described = describe();
        RELOCO_RETURN_IF_ERROR(read_array());
        return described;
      }
    }
    chip_width_ = 1;
    RELOCO_RETURN_IF_ERROR(read_array());
    return reloco::unexpected(error::not_found);
  }

  [[nodiscard]] reloco::result<void> describe() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t commands, query16(0x13));
    if (commands != 1 && commands != 2 && commands != 3)
      return reloco::unexpected(error::unsupported_operation);
    intel_ = commands != 2;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t buffer_log2, query16(0x2A));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t buffer_time, query(0x20)); // 0: none, whatever its size says
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t regions, query(0x2C));
    if (regions == 0 || regions > 4)
      return reloco::unexpected(error::unsupported_operation);
    std::size_t at = 0;
    for (std::size_t i = 0; i < regions; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t count, query16(0x2D + 4 * i));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t units, query16(0x2F + 4 * i));
      const std::size_t size = (units == 0 ? 128 : std::size_t{256} * units) * chips();
      if (reloco::saturating_sum(count, 1U) > sector_count_) {
        sector_count_ = std::size_t{count} + 1;
        sector_size_ = size;
        offset_ = at;
      }
      at += size * (std::size_t{count} + 1);
    }
    buffered_ = buffer_time != 0 && buffer_log2 != 0 && buffer_log2 < 12;
    buffer_ = buffered_ ? (std::size_t{1} << buffer_log2) * chips() : width_;
    program_size_ = opts_.program_size == 0 ? width_ : opts_.program_size;
    if (program_size_ % width_ != 0 || program_size_ > 32 || (program_size_ & (program_size_ - 1)) != 0)
      return reloco::unexpected(error::invalid_argument);
    if (program_size_ > buffer_ || buffer_ > sector_size_)
      return reloco::unexpected(error::unsupported_operation);
    return {};
  }

  // ---- Intel's commands ----

  /** Waits for all chips, and says what went wrong in any. */
  [[nodiscard]] reloco::result<void> intel_wait(std::size_t at, std::uint32_t timeout_ms) const noexcept {
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      const bool late = env_.now_ms() - start > timeout_ms;
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t status, get(at));
      if ((status & each(0x80)) == each(0x80)) {
        if ((status & each(0x3A)) == 0)
          return {};
        RELOCO_RETURN_IF_ERROR(command(at, 0x50)); // clear the status
        return reloco::unexpected((status & each(0x02)) != 0 ? error::permission_denied : error::io_error);
      }
      if (late)
        return reloco::unexpected(error::timed_out);
      env_.relax();
    }
  }
  /** Ends an operation that returned @p r. */
  [[nodiscard]] reloco::result<void> intel_end(std::size_t at, reloco::result<void> r) const noexcept {
    const auto back = command(at, 0xFF);
    return r ? back : r;
  }
  [[nodiscard]] reloco::result<void> intel_program(std::size_t at, reloco::span<const std::byte> data) const noexcept {
    return intel_end(at, buffered_ ? intel_buffer(at, data) : intel_words(at, data));
  }
  [[nodiscard]] reloco::result<void> intel_words(std::size_t at, reloco::span<const std::byte> data) const noexcept {
    for (std::size_t i = 0; i < data.size(); i += width_) {
      RELOCO_RETURN_IF_ERROR(command(at + i, 0x40));
      RELOCO_RETURN_IF_ERROR(put(at + i, word_of(data.subspan(i, width_))));
      RELOCO_RETURN_IF_ERROR(intel_wait(at + i, opts_.program_timeout_ms));
    }
    return {};
  }
  [[nodiscard]] reloco::result<void> intel_buffer(std::size_t at, reloco::span<const std::byte> data) const noexcept {
    RELOCO_RETURN_IF_ERROR(command(at, 0x50));
    RELOCO_RETURN_IF_ERROR(command(at, 0xE8));
    RELOCO_RETURN_IF_ERROR(intel_wait(at, opts_.program_timeout_ms)); // until a buffer is free
    RELOCO_RETURN_IF_ERROR(command(at, static_cast<std::uint32_t>(data.size() / width_ - 1)));
    for (std::size_t i = 0; i < data.size(); i += width_)
      RELOCO_RETURN_IF_ERROR(put(at + i, word_of(data.subspan(i, width_))));
    RELOCO_RETURN_IF_ERROR(command(at, 0xD0));
    return intel_wait(at, opts_.program_timeout_ms);
  }
  [[nodiscard]] reloco::result<void> intel_erase(std::size_t at) const noexcept {
    RELOCO_RETURN_IF_ERROR(command(at, 0x20));
    RELOCO_RETURN_IF_ERROR(command(at, 0xD0));
    return intel_end(at, intel_wait(at, opts_.erase_timeout_ms));
  }

  /** Does @p operation in the sector at @p at; if that is locked, unlocks it and tries again. */
  template <typename Operation>
  [[nodiscard]] reloco::result<void> with_unlock(std::size_t at, const Operation &operation) const noexcept {
    const auto r = operation();
    if (r || r.error() != error::permission_denied || !intel_)
      return r;
    const std::size_t sector = offset_ + at - at % sector_size_;
    RELOCO_RETURN_IF_ERROR(command(sector, 0x60));
    RELOCO_RETURN_IF_ERROR(command(sector, 0xD0));
    RELOCO_RETURN_IF_ERROR(intel_end(sector, intel_wait(sector, opts_.program_timeout_ms)));
    return operation();
  }

  // ---- AMD's commands ----

  [[nodiscard]] reloco::result<void> amd_prefix() const noexcept {
    RELOCO_RETURN_IF_ERROR(command(std::size_t{0x555} * width_, 0xAA));
    return command(std::size_t{0x2AA} * width_, 0x55);
  }
  /** Waits until @p at reads as @p wanted: until then, the chips answer with their status. */
  [[nodiscard]] reloco::result<void> amd_wait(std::size_t at, std::uint32_t wanted,
                                              std::uint32_t timeout_ms) const noexcept {
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      const bool late = env_.now_ms() - start > timeout_ms;
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, get(at));
      if (v == wanted)
        return {};
      const auto gave_up = [&](std::uint32_t status) noexcept { // bit 5, while bit 7 is still the wrong one
        return ((status ^ wanted) & ((status & each(0x20)) << 2)) != 0;
      };
      if (late || gave_up(v)) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint32_t again, get(at)); // it may have finished just now
        if (again == wanted)
          return {};
        if (late || gave_up(again)) {
          RELOCO_RETURN_IF_ERROR(amd_prefix()); // also ends what a buffer began
          RELOCO_RETURN_IF_ERROR(command(std::size_t{0x555} * width_, 0xF0));
          return reloco::unexpected(late ? error::timed_out : error::io_error);
        }
      }
      env_.relax();
    }
  }
  [[nodiscard]] reloco::result<void> amd_program(std::size_t at, reloco::span<const std::byte> data) const noexcept {
    if (buffered_) {
      const std::size_t sector = at - (at - offset_) % sector_size_;
      RELOCO_RETURN_IF_ERROR(amd_prefix());
      RELOCO_RETURN_IF_ERROR(command(sector, 0x25));
      RELOCO_RETURN_IF_ERROR(command(sector, static_cast<std::uint32_t>(data.size() / width_ - 1)));
      for (std::size_t i = 0; i < data.size(); i += width_)
        RELOCO_RETURN_IF_ERROR(put(at + i, word_of(data.subspan(i, width_))));
      RELOCO_RETURN_IF_ERROR(command(sector, 0x29));
      const std::size_t last = data.size() - width_;
      return amd_wait(at + last, word_of(data.subspan(last, width_)), opts_.program_timeout_ms);
    }
    for (std::size_t i = 0; i < data.size(); i += width_) {
      const std::uint32_t word = word_of(data.subspan(i, width_));
      RELOCO_RETURN_IF_ERROR(amd_prefix());
      RELOCO_RETURN_IF_ERROR(command(std::size_t{0x555} * width_, 0xA0));
      RELOCO_RETURN_IF_ERROR(put(at + i, word));
      RELOCO_RETURN_IF_ERROR(amd_wait(at + i, word, opts_.program_timeout_ms));
    }
    return {};
  }
  [[nodiscard]] reloco::result<void> amd_erase(std::size_t at) const noexcept {
    RELOCO_RETURN_IF_ERROR(amd_prefix());
    RELOCO_RETURN_IF_ERROR(command(std::size_t{0x555} * width_, 0x80));
    RELOCO_RETURN_IF_ERROR(amd_prefix());
    RELOCO_RETURN_IF_ERROR(command(at, 0x30));
    return amd_wait(at, ones(), opts_.erase_timeout_ms);
  }

  io_space_ref<Space> regs_;
  const Env &env_;
  cfi_flash_options opts_;
  unsigned width_;
  unsigned chip_width_ = 1;
  bool intel_ = true;
  bool buffered_ = false;
  std::size_t sector_size_ = 0;
  std::size_t sector_count_ = 0;
  std::size_t offset_ = 0;
  std::size_t buffer_ = 1;
  std::size_t program_size_ = 1;
};

} // namespace structo::hw
