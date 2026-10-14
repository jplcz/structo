// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file tzpc.hpp
 * @brief `structo::sim::tzpc`: a behavioural model of the Arm TrustZone Protection Controller (BP147-style) on
 * top of the simulator framework. It implements the register map of `structo::arch::arm::tzpc_regs`, so the real
 * driver `structo::arch::arm::tzpc` runs unchanged against it, and optionally enforces the protection bits as a
 * `bus` filter over a table of peripheral address ranges. See docs/sim_tz.md for the full rule set.
 *
 * @code
 * structo::sim::tzpc pc;
 * structo::sim::bus<8, 2> bus;                                  // the peripheral bus
 *
 * // Peripheral 5 (a UART at 0x0900'0000, 4 KiB) is governed by DECPROT bank 0, bit 5.
 * (void)pc.try_map_peripheral(5, 0x0900'0000, 0x1000);
 * (void)bus.try_map(0x0900'0000, uart_device);                  // uart_device: a structo::sim::device of yours
 * (void)bus.try_map(0x0a00'0000, pc.registers("tzpc"));         // the TZPC's own 4 KiB register page
 * (void)pc.attach(bus);                                         // non-secure accesses to secure-only peripherals
 *                                                               // now end in bus_status::denied
 *
 * // sink: called with (ctx, bank, new status) every time a DECPROT bank changes -- wire it to your firewall model.
 * pc.set_change_hook(&on_decprot, &my_firewall);
 * @endcode
 */

#include "../../arch/arm/tzpc.hpp"
#include "../bus.hpp"
#include "../device.hpp"
#include "../reg_bank.hpp"
#include "../sim_types.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief Called with the new status of a DECPROT bank whenever it changes (or after reset, for every bank). */
using tzpc_change_fn = void (*)(void *ctx, unsigned bank, std::uint32_t status) noexcept;

namespace detail {

namespace tzp = structo::arch::arm::tzpc_regs;

inline constexpr std::size_t tzpc_idx_r0size = 0;
inline constexpr std::size_t tzpc_idx_decprot = 1; // 3 banks x (status, set, clear)
inline constexpr std::size_t tzpc_idx_id = tzpc_idx_decprot + 3 * tzp::decprot_banks;
inline constexpr std::size_t tzpc_reg_count = tzpc_idx_id + 8;

[[nodiscard]] constexpr reloco::array<reg_def, tzpc_reg_count> make_tzpc_defs(reg_write_fn wr) noexcept {
  reloco::array<reg_def, tzpc_reg_count> d{};
  d[tzpc_idx_r0size] = reg_def{tzp::reg_r0size, 0x200, ~tzp::r0size_mask, 0, 0, 0, nullptr, nullptr};
  for (std::size_t b = 0; b < tzp::decprot_banks; ++b) {
    const std::uint32_t off = tzp::decprot_status_offset(static_cast<unsigned>(b));
    const std::size_t i = tzpc_idx_decprot + 3 * b;
    d[i + 0] = reg_def{off, 0, 0xffff'ffffu, 0, 0, 0, nullptr, nullptr};                      // status: read-only
    d[i + 1] = reg_def{off + tzp::decprot_set_offset, 0, 0, 0, 0, 0, nullptr, wr}; // set: write-only trigger
    d[i + 2] = reg_def{off + tzp::decprot_clr_offset, 0, 0, 0, 0, 0, nullptr, wr}; // clear: write-only trigger
  }
  // PERIPHID0..3 (model values) then the standard PrimeCell PCELLID0..3 = 0xB105F00D.
  const reloco::array<std::uint32_t, 8> ids{{0x70, 0x10, 0x04, 0x00, 0x0d, 0xf0, 0x05, 0xb1}};
  for (std::size_t k = 0; k < 8; ++k)
    d[tzpc_idx_id + k] = reg_def{static_cast<std::uint32_t>(tzp::reg_periph_id0 + 4 * k), ids[k], 0xffff'ffffu, 0, 0,
                                 0, nullptr, nullptr};
  return d;
}

} // namespace detail

/** @brief TZPC model. Owns its register bank, so it is neither copyable nor movable. */
class RELOCO_OWNER tzpc {
public:
  /** @brief Capacity of the peripheral address-range table used by `try_map_peripheral()` / `attach()`. */
  static constexpr std::size_t max_ranges = 32;

  tzpc() noexcept : defs_(detail::make_tzpc_defs(&hook_write)), bank_(defs_) {
    bank_.set_context(this);
    bank_.set_reset_hook(&hook_reset);
    bank_.reset();
  }
  tzpc(const tzpc &) = delete;
  tzpc &operator=(const tzpc &) = delete;
  tzpc(tzpc &&) = delete;
  tzpc &operator=(tzpc &&) = delete;

  /** @brief When `true` (the default) the register page rejects non-secure accesses with `bus_status::denied`. */
  void set_secure_only_registers(bool secure_only) noexcept { secure_only_ = secure_only; }

  /** @brief The register page as a mappable device of @p window_size bytes. */
  [[nodiscard]] device registers(const char *RELOCO_STATIC_STR name = "tzpc",
                                 std::uint64_t window_size = 0x1000) & noexcept RELOCO_LIFETIMEBOUND {
    return device(&reg_ops, this, window_size, name);
  }

  /** @brief Installs the DECPROT change notification (`nullptr` clears it). */
  void set_change_hook(tzpc_change_fn fn, void *ctx) noexcept {
    hook_ = fn;
    hook_ctx_ = ctx;
  }

  void reset() noexcept { bank_.reset(); }

  /** @brief DECPROT status word of @p bank; `out_of_range` beyond bank 2. */
  [[nodiscard]] reloco::result<std::uint32_t> try_decprot(unsigned bank) const noexcept {
    if (bank >= detail::tzp::decprot_banks)
      return reloco::unexpected(reloco::error::out_of_range);
    return bank_.value(detail::tzpc_idx_decprot + 3 * bank);
  }

  /** @brief Whether non-secure access to @p peripheral is permitted; `out_of_range` beyond 95. */
  [[nodiscard]] reloco::result<bool> try_is_non_secure(unsigned peripheral) const noexcept {
    const auto v = try_decprot(peripheral / 32);
    if (!v)
      return reloco::unexpected(v.error());
    return ((*v >> (peripheral % 32)) & 1u) != 0;
  }

  /** @brief Secure on-chip RAM size in bytes (the `R0SIZE` output). */
  [[nodiscard]] std::uint64_t secure_ram_size() const noexcept {
    return static_cast<std::uint64_t>(bank_.value(detail::tzpc_idx_r0size) & detail::tzp::r0size_mask)
           << detail::tzp::r0size_shift;
  }

  /**
   * @brief Declares that peripheral @p peripheral (0..95) occupies `[base, base + size)`, for `attach()`.
   * `out_of_range` (bad id or wrapping range), `invalid_argument` (zero size), `capacity_exceeded` (full).
   */
  [[nodiscard]] reloco::result<void> try_map_peripheral(unsigned peripheral, std::uint64_t base,
                                                        std::uint64_t size) noexcept {
    if (size == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (peripheral >= detail::tzp::max_peripherals || size - 1 > UINT64_MAX - base)
      return reloco::unexpected(reloco::error::out_of_range);
    if (range_count_ == max_ranges)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    ranges_[range_count_++] = range{base, size, peripheral};
    return {};
  }

  /** @brief Whether @p t may proceed: non-secure transactions are refused inside the range of a peripheral whose
   * protection bit is 0; everything else (secure/realm/root initiators, unmapped addresses) passes. */
  [[nodiscard]] bool permits(const txn &t) const noexcept {
    if (t.state != security_state::non_secure)
      return true;
    for (std::size_t i = 0; i < range_count_; ++i) {
      const range &r = ranges_[i];
      if (t.address >= r.base && t.address - r.base < r.size) {
        const auto ns = try_is_non_secure(r.peripheral);
        return ns && *ns;
      }
    }
    return true;
  }

  /** @brief Adds the protection filter to @p b (all of its mappings). Fails with the bus's own error. */
  template <std::size_t M, std::size_t F> [[nodiscard]] reloco::result<void> attach(bus<M, F> &b) noexcept {
    return b.try_add_filter(&bus_filter, this); // NOLINT(reloco-no-raw-pointer): filter ctx
  }

  /** @brief The register bank (hardware side: bypasses masks), for tests and tooling. */
  [[nodiscard]] reg_bank<detail::tzpc_reg_count> &bank() & noexcept RELOCO_LIFETIMEBOUND { return bank_; }
  [[nodiscard]] reg_bank<detail::tzpc_reg_count> &bank() && = delete;

private:
  struct RELOCO_POINTER range {
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    unsigned peripheral = 0;
  };

  // NOLINTBEGIN(reloco-no-raw-pointer): raw function-pointer hooks and contexts are the framework's ABI
  void notify(unsigned bank) noexcept {
    if (hook_ != nullptr)
      hook_(hook_ctx_, bank, bank_.value(detail::tzpc_idx_decprot + 3 * bank));
  }

  static std::uint32_t hook_write(void *ctx, std::size_t index, std::uint32_t /*old_value*/, std::uint32_t /*new_value*/,
                                  std::uint32_t raw) noexcept {
    auto &s = *static_cast<tzpc *>(ctx);
    const std::size_t rel = index - detail::tzpc_idx_decprot;
    const auto bank = static_cast<unsigned>((rel / 3) & 0xffu);
    const std::size_t status = detail::tzpc_idx_decprot + 3 * bank;
    const std::uint32_t before = s.bank_.value(status);
    if (rel % 3 == 1)
      s.bank_.set_bits(status, raw);
    else
      s.bank_.clear_bits(status, raw);
    if (s.bank_.value(status) != before)
      s.notify(bank);
    return 0; // the set/clear registers are write-only triggers and read as zero
  }

  static void hook_reset(void *ctx) noexcept {
    auto &s = *static_cast<tzpc *>(ctx);
    for (unsigned b = 0; b < detail::tzp::decprot_banks; ++b)
      s.notify(b);
  }

  static bool bus_filter(void *ctx, const txn &t, std::size_t /*mapping*/) noexcept {
    return static_cast<const tzpc *>(ctx)->permits(t);
  }

  static bus_status reg_access(void *ctx, std::uint64_t offset, txn *t) noexcept {
    auto &s = *static_cast<tzpc *>(ctx);
    if (s.secure_only_ && t->state == security_state::non_secure)
      return bus_status::denied;
    return s.bank_.access(offset, t);
  }
  static void reg_reset(void *ctx) noexcept { static_cast<tzpc *>(ctx)->reset(); }
  static constexpr device_ops reg_ops{&reg_access, &reg_reset};

  tzpc_change_fn hook_ = nullptr;
  void *hook_ctx_ = nullptr;
  // NOLINTEND(reloco-no-raw-pointer)

  reloco::array<reg_def, detail::tzpc_reg_count> defs_;
  reg_bank<detail::tzpc_reg_count> bank_;
  reloco::array<range, max_ranges> ranges_{};
  std::size_t range_count_ = 0;
  bool secure_only_ = true;
};

} // namespace structo::sim
