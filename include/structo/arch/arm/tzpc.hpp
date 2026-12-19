// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file tzpc.hpp
 * @brief `structo::arch::arm::tzpc`: a driver for the Arm TrustZone Protection Controller (BP147-style TZPC),
 * plus the register map (`structo::arch::arm::tzpc_regs`) shared with any model of the same layout (e.g. the
 * `structo::sim` simulator block).
 *
 * The TZPC is a bank of *protection bits*, one per peripheral, driving the NS-access-permitted inputs of the
 * system's peripheral firewalls; plus `R0SIZE`, the size of the secure region of on-chip RAM, in 4 KiB units.
 * Peripheral `p` lives in `DECPROT[p / 32]`, bit `p % 32`; **1 = non-secure accesses are permitted**, 0 =
 * secure-only (the reset state). Each bank has three registers: a read-only status, a write-1-to-set and a
 * write-1-to-clear register, so software never needs read-modify-write.
 *
 * All TZPC registers are themselves reachable from the secure world only.
 *
 * @code
 * structo::mmio_space_backend backend(tzpc_window, 0x1000);        // the TZPC's 4 KiB register page
 * structo::io_space_ref<structo::device_io_space> regs(backend);
 * structo::arch::arm::tzpc pc(regs);
 *
 * (void)pc.try_set_secure_ram_size(0x20'0000);   // bytes, multiple of 4 KiB: first 2 MiB of on-chip RAM secure
 * (void)pc.try_set_non_secure(5);                // peripheral 5 (say, a UART) becomes accessible to non-secure
 * (void)pc.try_set_secure(5);                    // ...and secure-only again
 * auto ns = pc.try_is_non_secure(5);             // result<bool>
 * (void)pc.try_set_decprot_mask(1, 0x0000'00f0); // bank 1: peripherals 36..39 non-secure in one write
 * @endcode
 *
 * ## Validation
 *
 * Like `uart_pl011.hpp`, validated by compilation plus end-to-end against the `structo::sim` `tzpc` block
 * (tests/test_sim_tz.cpp).
 */

#include "../../io_space_ref.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::arch::arm::tzpc_regs {

inline constexpr std::uint32_t reg_r0size = 0x000;       ///< Secure RAM size in 4 KiB units, bits [9:0].
inline constexpr std::uint32_t reg_decprot_base = 0x800; ///< Bank n status at `reg_decprot_base + n * decprot_stride`.
inline constexpr std::uint32_t decprot_stride = 0x0c;    ///< Bank stride: status, set (+4), clear (+8).
inline constexpr std::uint32_t decprot_set_offset = 0x4;
inline constexpr std::uint32_t decprot_clr_offset = 0x8;
inline constexpr std::uint32_t reg_periph_id0 = 0xfe0; ///< PERIPHID0..3 then PCELLID0..3, 4 bytes apart.
inline constexpr std::uint32_t reg_cell_id0 = 0xff0;

inline constexpr unsigned decprot_banks = 3; ///< Banks implemented: 96 peripherals.
inline constexpr unsigned max_peripherals = decprot_banks * 32;
inline constexpr std::uint32_t r0size_mask = 0x3ff;
inline constexpr unsigned r0size_shift = 12; ///< R0SIZE unit: 4 KiB.

[[nodiscard]] constexpr std::uint32_t decprot_status_offset(unsigned bank) noexcept {
  return reg_decprot_base + bank * decprot_stride;
}
[[nodiscard]] constexpr std::uint32_t decprot_set_reg(unsigned bank) noexcept {
  return decprot_status_offset(bank) + decprot_set_offset;
}
[[nodiscard]] constexpr std::uint32_t decprot_clr_reg(unsigned bank) noexcept {
  return decprot_status_offset(bank) + decprot_clr_offset;
}

} // namespace structo::arch::arm::tzpc_regs

namespace structo::arch::arm {

/** @brief Driver for a TZPC register window bound to a caller-supplied `io_space_ref<device_io_space>`. */
class RELOCO_POINTER tzpc {
public:
  /** @brief Binds to @p regs; @p base is the byte offset of the TZPC page in @p regs's address space. */
  explicit tzpc(structo::io_space_ref<structo::device_io_space> regs RELOCO_LIFETIMEBOUND,
                std::uint64_t base = 0) noexcept
      : regs_(regs), base_(base) {}

  /** @brief Sets the secure on-chip RAM size to @p bytes. `invalid_argument` unless a multiple of 4 KiB and at
   * most 1023 units. */
  [[nodiscard]] reloco::result<void> try_set_secure_ram_size(std::uint64_t bytes) noexcept {
    const std::uint64_t unit = std::uint64_t{1} << tzpc_regs::r0size_shift;
    if ((bytes % unit) != 0 || bytes / unit > tzpc_regs::r0size_mask)
      return reloco::unexpected(reloco::error::invalid_argument);
    return write_reg(tzpc_regs::reg_r0size, static_cast<std::uint32_t>((bytes / unit) & tzpc_regs::r0size_mask));
  }

  /** @brief The secure RAM size in bytes. */
  [[nodiscard]] reloco::result<std::uint64_t> try_secure_ram_size() noexcept {
    const auto v = read_reg(tzpc_regs::reg_r0size);
    if (!v)
      return reloco::unexpected(v.error());
    return static_cast<std::uint64_t>(*v & tzpc_regs::r0size_mask) << tzpc_regs::r0size_shift;
  }

  /** @brief Lets non-secure accesses reach @p peripheral (0..95). `out_of_range` otherwise. */
  [[nodiscard]] reloco::result<void> try_set_non_secure(unsigned peripheral) noexcept {
    if (peripheral >= tzpc_regs::max_peripherals)
      return reloco::unexpected(reloco::error::out_of_range);
    return write_reg(tzpc_regs::decprot_set_reg(peripheral / 32), 1u << (peripheral % 32));
  }

  /** @brief Makes @p peripheral (0..95) secure-only. `out_of_range` otherwise. */
  [[nodiscard]] reloco::result<void> try_set_secure(unsigned peripheral) noexcept {
    if (peripheral >= tzpc_regs::max_peripherals)
      return reloco::unexpected(reloco::error::out_of_range);
    return write_reg(tzpc_regs::decprot_clr_reg(peripheral / 32), 1u << (peripheral % 32));
  }

  /** @brief Whether non-secure accesses to @p peripheral are permitted. */
  [[nodiscard]] reloco::result<bool> try_is_non_secure(unsigned peripheral) noexcept {
    if (peripheral >= tzpc_regs::max_peripherals)
      return reloco::unexpected(reloco::error::out_of_range);
    const auto v = read_reg(tzpc_regs::decprot_status_offset(peripheral / 32));
    if (!v)
      return reloco::unexpected(v.error());
    return ((*v >> (peripheral % 32)) & 1u) != 0;
  }

  /** @brief Status of bank @p bank (0..2): bit n set = peripheral `bank * 32 + n` is non-secure. */
  [[nodiscard]] reloco::result<std::uint32_t> try_decprot_status(unsigned bank) noexcept {
    if (bank >= tzpc_regs::decprot_banks)
      return reloco::unexpected(reloco::error::out_of_range);
    return read_reg(tzpc_regs::decprot_status_offset(bank));
  }

  /** @brief Makes the peripherals in @p mask (bit n of bank @p bank) non-secure in a single write. */
  [[nodiscard]] reloco::result<void> try_set_decprot_mask(unsigned bank, std::uint32_t mask) noexcept {
    if (bank >= tzpc_regs::decprot_banks)
      return reloco::unexpected(reloco::error::out_of_range);
    return write_reg(tzpc_regs::decprot_set_reg(bank), mask);
  }

  /** @brief Makes the peripherals in @p mask (bit n of bank @p bank) secure-only in a single write. */
  [[nodiscard]] reloco::result<void> try_clear_decprot_mask(unsigned bank, std::uint32_t mask) noexcept {
    if (bank >= tzpc_regs::decprot_banks)
      return reloco::unexpected(reloco::error::out_of_range);
    return write_reg(tzpc_regs::decprot_clr_reg(bank), mask);
  }

  /** @brief The 32-bit PrimeCell identification (PCELLID0..3, 0xB105F00D for a conforming cell). */
  [[nodiscard]] reloco::result<std::uint32_t> try_cell_id() noexcept {
    std::uint32_t id = 0;
    for (unsigned i = 0; i < 4; ++i) {
      const auto b = read_reg(tzpc_regs::reg_cell_id0 + i * 4);
      if (!b)
        return reloco::unexpected(b.error());
      id |= (*b & 0xffu) << (i * 8);
    }
    return id;
  }

private:
  [[nodiscard]] reloco::result<void> write_reg(std::uint32_t offset, std::uint32_t value) noexcept {
    return regs_.write(structo::io_address<std::uint32_t, structo::device_io_space>{base_ + offset}, value);
  }
  [[nodiscard]] reloco::result<std::uint32_t> read_reg(std::uint32_t offset) noexcept {
    return regs_.read(structo::io_address<std::uint32_t, structo::device_io_space>{base_ + offset});
  }

  structo::io_space_ref<structo::device_io_space> regs_;
  std::uint64_t base_{};
};

} // namespace structo::arch::arm
