// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file tzasc400.hpp
 * @brief `structo::sim::tzasc400`: a behavioural model of the Arm CoreLink TZC-400 TrustZone Address Space
 * Controller on top of the simulator framework (`reg_bank`, `bus`, `irq_out`). It implements the register map of
 * `structo::arch::arm::tzc400` (so the real driver `structo::arch::arm::tzasc400` runs unchanged against it),
 * and enforces the region table on transactions. See docs/sim_tz.md for the full rule set.
 *
 * Two ways to put it in the data path:
 *  - `tzasc400_guard`: a `device` that wraps the protected target (the DRAM model) and applies the exact
 *    hardware reaction -- bus error, or silent read-as-zero / write-ignored, per `ACTION`;
 *  - `attach()`: a `bus` filter. A bus filter can only deny, so a blocked access always ends in
 *    `bus_status::denied`, whatever `ACTION` says (the failure is still recorded and the interrupt raised).
 *
 * @code
 * structo::sim::tzasc400 tzc;                              // 4 filters, 9 regions, 40-bit addresses
 * structo::sim::bus<4, 2> cpu_bus;                         // the address space the CPU sees
 *
 * // dram_device: a structo::sim::device of yours modelling the memory behind the controller.
 * // The guard sits in front of it, behind TZC filter 0 (the memory port the DRAM hangs off).
 * structo::sim::tzasc400_guard guard(tzc, dram_device, 0);
 * (void)cpu_bus.try_map(0x8000'0000, guard.as_device("dram"));          // guarded DRAM, window = dram size
 * (void)cpu_bus.try_map(0x1200'0000, tzc.registers("tzc400"));          // the TZC-400's own 4 KiB register page
 *
 * // gic_pin_sink / gic: wherever tzc_int should go (see irq.hpp).
 * tzc.irq().connect(&gic_pin_sink, &gic);
 *
 * // The driver (or a test) programs it through the bus, exactly like on hardware.
 * @endcode
 */

#include "../../arch/arm/tzasc400.hpp"
#include "../bus.hpp"
#include "../device.hpp"
#include "../irq.hpp"
#include "../reg_bank.hpp"
#include "../sim_types.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief What the model implements; out-of-range values are clamped (filters 1..4, regions 1..9, width 1..64). */
struct RELOCO_COPYABLE tzasc400_config {
  unsigned filters = 4;
  unsigned regions = 9; ///< Including the background region 0.
  unsigned address_width = 40;
};

/** @brief Outcome of `tzasc400::check()`. */
enum class tz_verdict : std::uint8_t {
  allow,        ///< Access permitted.
  block_silent, ///< Blocked; hardware answers OKAY with zero data / ignored write (`ACTION` bit 0 clear).
  block_error,  ///< Blocked; hardware answers with a bus error (`ACTION` bit 0 set).
};

namespace detail {

namespace tzc = structo::arch::arm::tzc400;

// Register table layout (indices into the bank).
inline constexpr std::size_t tzasc_idx_build = 0;
inline constexpr std::size_t tzasc_idx_action = 1;
inline constexpr std::size_t tzasc_idx_gate = 2;
inline constexpr std::size_t tzasc_idx_spec = 3;
inline constexpr std::size_t tzasc_idx_int_status = 4;
inline constexpr std::size_t tzasc_idx_int_clear = 5;
inline constexpr std::size_t tzasc_idx_fail = 6;                                       // 4 filters x 4
inline constexpr std::size_t tzasc_idx_region = tzasc_idx_fail + 4 * tzc::max_filters; // 9 regions x 6
inline constexpr std::size_t tzasc_idx_id = tzasc_idx_region + 6 * tzc::max_regions;   // 12 id registers
inline constexpr std::size_t tzasc_reg_count = tzasc_idx_id + 12;

inline constexpr std::uint32_t tzasc_top_low_ones = tzc::granule - 1;

/** @brief Builds the static register table; hooks are attached to every register they service. */
[[nodiscard]] constexpr reloco::array<reg_def, tzasc_reg_count> make_tzasc_defs(reg_read_fn rd,
                                                                                 reg_write_fn wr) noexcept {
  reloco::array<reg_def, tzasc_reg_count> d{};
  d[tzasc_idx_build] = reg_def{tzc::reg_build_config, 0, 0xffff'ffffu, 0, 0, 0, nullptr, nullptr};
  d[tzasc_idx_action] = reg_def{tzc::reg_action, 0, ~0x3u, 0, 0, 0, nullptr, wr};
  d[tzasc_idx_gate] = reg_def{tzc::reg_gate_keeper, 0, ~0xfu, 0, 0, 0, nullptr, wr};
  d[tzasc_idx_spec] = reg_def{tzc::reg_speculation_ctrl, 0, ~0x3u, 0, 0, 0, nullptr, nullptr};
  d[tzasc_idx_int_status] = reg_def{tzc::reg_int_status, 0, 0xffff'ffffu, 0, 0, 0, nullptr, nullptr};
  d[tzasc_idx_int_clear] = reg_def{tzc::reg_int_clear, 0, 0, 0, 0, 0, nullptr, wr};
  for (std::size_t f = 0; f < tzc::max_filters; ++f)
    for (std::size_t k = 0; k < 4; ++k)
      d[tzasc_idx_fail + 4 * f + k] = reg_def{static_cast<std::uint32_t>(tzc::reg_fail_base + f * tzc::fail_stride + 4 * k),
                                              0, 0xffff'ffffu, 0, 0, 0, rd, nullptr};
  for (std::size_t r = 0; r < tzc::max_regions; ++r) {
    const std::uint32_t base = static_cast<std::uint32_t>(tzc::reg_region_base + r * tzc::region_stride);
    const bool bg = r == 0;
    const std::size_t i = tzasc_idx_region + 6 * r;
    d[i + 0] = reg_def{base + 0x00, 0, bg ? 0xffff'ffffu : tzasc_top_low_ones, 0, 0, 0, rd, wr};
    d[i + 1] = reg_def{base + 0x04, 0, bg ? 0xffff'ffffu : 0u, 0, 0, 0, rd, wr};
    d[i + 2] = reg_def{base + 0x08, bg ? 0xffff'ffffu : tzasc_top_low_ones, bg ? 0xffff'ffffu : tzasc_top_low_ones,
                       0, 0, 0, rd, wr};
    d[i + 3] = reg_def{base + 0x0c, bg ? 0xffff'ffffu : 0u, bg ? 0xffff'ffffu : 0u, 0, 0, 0, rd, wr};
    // Region 0: filter enables are hard-wired on and it starts permissive for the secure world.
    d[i + 4] = reg_def{base + 0x10, bg ? 0xc000'000fu : 0u, bg ? ~0xc000'0000u : ~0xc000'000fu, 0, 0, 0, rd, wr};
    d[i + 5] = reg_def{base + 0x14, bg ? 0xffff'ffffu : 0u, 0, 0, 0, 0, rd, wr};
  }
  // PID4..7, PID0..3, CID0..3 (part number 0x460).
  const reloco::array<std::uint32_t, 12> ids{{0x04, 0, 0, 0, 0x60, 0xb4, 0x0b, 0x00, 0x0d, 0xf0, 0x05, 0xb1}};
  for (std::size_t k = 0; k < 12; ++k)
    d[tzasc_idx_id + k] = reg_def{static_cast<std::uint32_t>(tzc::reg_periph_id4 + 4 * k), ids[k], 0xffff'ffffu, 0, 0,
                                  0, nullptr, nullptr};
  return d;
}

} // namespace detail

/**
 * @brief TZC-400 model. Owns its register bank and its interrupt line, so it is neither copyable nor movable;
 * devices and guards made from it must not outlive it.
 */
class RELOCO_OWNER tzasc400 {
public:
  explicit tzasc400(tzasc400_config cfg = {}) noexcept
      : cfg_(clamp(cfg)), defs_(detail::make_tzasc_defs(&hook_read, &hook_write)), bank_(defs_) {
    for (unsigned f = 0; f < 4; ++f)
      ports_[f] = port{this, f};
    bank_.set_context(this);
    bank_.set_reset_hook(&hook_reset);
    bank_.reset();
  }
  tzasc400(const tzasc400 &) = delete;
  tzasc400 &operator=(const tzasc400 &) = delete;
  tzasc400(tzasc400 &&) = delete;
  tzasc400 &operator=(tzasc400 &&) = delete;

  [[nodiscard]] const tzasc400_config &config() const & noexcept RELOCO_LIFETIMEBOUND { return cfg_; }
  [[nodiscard]] const tzasc400_config &config() const && = delete;

  /** @brief The `tzc_int` interrupt output (high while `ACTION` bit 1 is set and any `INT_STATUS` bit is). */
  [[nodiscard]] irq_out &irq() & noexcept RELOCO_LIFETIMEBOUND { return irq_; }
  [[nodiscard]] irq_out &irq() && = delete;

  /** @brief When `true` (the default) the register page rejects non-secure accesses with `bus_status::denied`. */
  void set_secure_only_registers(bool secure_only) noexcept { secure_only_ = secure_only; }

  /** @brief The register page as a mappable device of @p window_size bytes (a TZC-400 page is 4 KiB). */
  [[nodiscard]] device registers(const char *RELOCO_STATIC_STR name = "tzasc400",
                                 std::uint64_t window_size = 0x1000) & noexcept RELOCO_LIFETIMEBOUND {
    return device(&reg_ops, this, window_size, name);
  }

  /** @brief Back to power-on state (registers, gates open, interrupt low). */
  void reset() noexcept { bank_.reset(); }

  /**
   * @brief Judges @p t on filter @p filter and, when blocked, records the failure (first failure per filter into
   * the fail registers + `INT_STATUS`, later ones into the overrun bit) and updates the interrupt line. The whole
   * access is judged by its start address; the region table is the one currently programmed.
   */
  [[nodiscard]] tz_verdict check(const txn &t, unsigned filter = 0) noexcept {
    if (filter >= cfg_.filters)
      return tz_verdict::allow;
    if (!gate_open(filter) || !permitted(t, filter)) {
      record(t, filter);
      return (bank_.value(detail::tzasc_idx_action) & 1u) != 0 ? tz_verdict::block_error : tz_verdict::block_silent;
    }
    return tz_verdict::allow;
  }

  /** @brief Adds this controller's filter @p filter to @p b (all mappings of that bus are protected); blocked
   * accesses end in `bus_status::denied`. `invalid_argument` for a bad filter, else the bus's own error. */
  template <std::size_t M, std::size_t F>
  [[nodiscard]] reloco::result<void> attach(bus<M, F> &b, unsigned filter = 0) noexcept {
    if (filter >= cfg_.filters)
      return reloco::unexpected(reloco::error::invalid_argument);
    return b.try_add_filter(&bus_filter, &ports_[filter]); // NOLINT(reloco-no-raw-pointer): filter ctx
  }

  /** @brief The register bank (hardware side: bypasses masks), for tests and tooling. */
  [[nodiscard]] reg_bank<detail::tzasc_reg_count> &bank() & noexcept RELOCO_LIFETIMEBOUND { return bank_; }
  [[nodiscard]] reg_bank<detail::tzasc_reg_count> &bank() && = delete;

private:
  // NOLINTBEGIN(reloco-no-raw-pointer): raw function-pointer hooks and contexts are the framework's ABI
  struct RELOCO_POINTER port {
    tzasc400 *self = nullptr;
    unsigned filter = 0;
  };

  [[nodiscard]] static tzasc400_config clamp(tzasc400_config c) noexcept {
    if (c.filters < 1)
      c.filters = 1;
    if (c.filters > detail::tzc::max_filters)
      c.filters = detail::tzc::max_filters;
    if (c.regions < 1)
      c.regions = 1;
    if (c.regions > detail::tzc::max_regions)
      c.regions = detail::tzc::max_regions;
    if (c.address_width < 1)
      c.address_width = 1;
    if (c.address_width > 64)
      c.address_width = 64;
    return c;
  }

  [[nodiscard]] std::uint32_t filter_mask() const noexcept { return (1u << cfg_.filters) - 1u; }

  /** Whether register @p index belongs to a filter or region this configuration does not implement. */
  [[nodiscard]] bool absent(std::size_t index) const noexcept {
    namespace d = detail;
    if (index >= d::tzasc_idx_fail && index < d::tzasc_idx_region)
      return (index - d::tzasc_idx_fail) / 4 >= cfg_.filters;
    if (index >= d::tzasc_idx_region && index < d::tzasc_idx_id)
      return (index - d::tzasc_idx_region) / 6 >= cfg_.regions;
    return false;
  }

  [[nodiscard]] bool gate_open(unsigned filter) const noexcept {
    return (((bank_.value(detail::tzasc_idx_gate) >> detail::tzc::gate_status_shift) >> filter) & 1u) != 0;
  }

  [[nodiscard]] std::uint64_t region_u64(std::size_t region, std::size_t lo_k) const noexcept {
    const std::size_t i = detail::tzasc_idx_region + 6 * region + lo_k;
    return (static_cast<std::uint64_t>(bank_.value(i + 1)) << 32) | bank_.value(i);
  }

  /** Highest matching enabled region for @p filter at @p address; region 0 always matches. */
  [[nodiscard]] std::size_t match_region(std::uint64_t address, unsigned filter) const noexcept {
    for (std::size_t r = cfg_.regions; r-- > 1;) {
      const std::uint32_t attr = bank_.value(detail::tzasc_idx_region + 6 * r + 4);
      if (((attr >> filter) & 1u) == 0)
        continue;
      const std::uint64_t base = region_u64(r, 0) & ~std::uint64_t{detail::tzasc_top_low_ones};
      const std::uint64_t top = region_u64(r, 2) | detail::tzasc_top_low_ones;
      if (base <= top && address >= base && address <= top)
        return r;
    }
    return 0;
  }

  [[nodiscard]] bool permitted(const txn &t, unsigned filter) const noexcept {
    const std::size_t r = match_region(t.address, filter);
    const std::uint32_t attr = bank_.value(detail::tzasc_idx_region + 6 * r + 4);
    const std::uint32_t ids = bank_.value(detail::tzasc_idx_region + 6 * r + 5);
    if (t.state != security_state::non_secure) { // secure, realm and root all count as the secure world
      const std::uint32_t sec = attr >> detail::tzc::attr_sec_shift;
      return ((sec >> (t.write ? 1u : 0u)) & 1u) != 0;
    }
    const std::uint32_t nsaid = t.master & 0xfu;
    const std::uint32_t en = t.write ? (ids >> detail::tzc::id_write_shift) : ids;
    return ((en >> nsaid) & 1u) != 0;
  }

  void record(const txn &t, unsigned filter) noexcept {
    namespace d = detail;
    const std::uint32_t bit = 1u << filter;
    if ((bank_.value(d::tzasc_idx_int_status) & bit) != 0) {
      bank_.set_bits(d::tzasc_idx_int_status, bit << d::tzc::int_overrun_shift);
    } else {
      bank_.set_bits(d::tzasc_idx_int_status, bit);
      const std::size_t f = d::tzasc_idx_fail + 4 * filter;
      bank_.set_value(f + 0, static_cast<std::uint32_t>(t.address & 0xffff'ffffu));
      bank_.set_value(f + 1, static_cast<std::uint32_t>((t.address >> 32) & 0xffff'ffffu));
      std::uint32_t ctl = 0;
      if (t.write)
        ctl |= 1u << d::tzc::fail_write_bit;
      if (t.state == security_state::non_secure)
        ctl |= 1u << d::tzc::fail_ns_bit;
      bank_.set_value(f + 2, ctl);
      bank_.set_value(f + 3, t.master);
    }
    update_irq();
  }

  void update_irq() noexcept {
    const bool want = (bank_.value(detail::tzasc_idx_action) & 2u) != 0 &&
                      (bank_.value(detail::tzasc_idx_int_status) & 0xfu & filter_mask()) != 0;
    irq_.set(want);
  }

  static std::uint32_t hook_read(void *ctx, std::size_t index, std::uint32_t value) noexcept {
    return static_cast<tzasc400 *>(ctx)->absent(index) ? 0u : value;
  }

  static std::uint32_t hook_write(void *ctx, std::size_t index, std::uint32_t old_value, std::uint32_t new_value,
                                  std::uint32_t raw) noexcept {
    auto &s = *static_cast<tzasc400 *>(ctx);
    namespace d = detail;
    if (s.absent(index))
      return old_value;
    switch (index) {
    case d::tzasc_idx_action:
      s.bank_.set_value(index, new_value);
      s.update_irq();
      return new_value;
    case d::tzasc_idx_gate: {
      const std::uint32_t req = new_value & s.filter_mask();
      return req | (req << d::tzc::gate_status_shift); // gates settle instantly in the model
    }
    case d::tzasc_idx_int_clear: {
      const std::uint32_t clr = raw & s.filter_mask();
      s.bank_.clear_bits(d::tzasc_idx_int_status, clr | (clr << d::tzc::int_overrun_shift));
      s.update_irq();
      return 0;
    }
    default:
      return new_value;
    }
  }

  static void hook_reset(void *ctx) noexcept {
    auto &s = *static_cast<tzasc400 *>(ctx);
    namespace d = detail;
    s.bank_.set_value(d::tzasc_idx_build, ((s.cfg_.filters - 1) << d::tzc::build_nf_shift) |
                                              ((s.cfg_.address_width - 1) << d::tzc::build_aw_shift) |
                                              ((s.cfg_.regions - 1) << d::tzc::build_nr_shift));
    s.bank_.set_value(d::tzasc_idx_gate, s.filter_mask() | (s.filter_mask() << d::tzc::gate_status_shift));
    s.irq_.set(false);
  }

  static bool bus_filter(void *ctx, const txn &t, std::size_t /*mapping*/) noexcept {
    auto &p = *static_cast<port *>(ctx);
    return p.self->check(t, p.filter) == tz_verdict::allow;
  }

  static bus_status reg_access(void *ctx, std::uint64_t offset, txn *t) noexcept {
    auto &s = *static_cast<tzasc400 *>(ctx);
    if (s.secure_only_ && t->state == security_state::non_secure)
      return bus_status::denied;
    return s.bank_.access(offset, t);
  }
  static void reg_reset(void *ctx) noexcept { static_cast<tzasc400 *>(ctx)->reset(); }
  static constexpr device_ops reg_ops{&reg_access, &reg_reset};
  // NOLINTEND(reloco-no-raw-pointer)

  tzasc400_config cfg_;
  reloco::array<reg_def, detail::tzasc_reg_count> defs_;
  reg_bank<detail::tzasc_reg_count> bank_;
  irq_out irq_;
  reloco::array<port, 4> ports_{};
  bool secure_only_ = true;
};

/**
 * @brief A protected target behind one TZC-400 filter: judges every access with `tzasc400::check()` and either
 * forwards it to the wrapped target or answers like the hardware (bus error -> `bus_status::denied`; silent ->
 * OKAY, reads return 0, writes dropped). The transaction's `address` must be the absolute address the region
 * table is programmed with, so map the guard on the bus that sees absolute addresses.
 */
class RELOCO_POINTER tzasc400_guard {
public:
  tzasc400_guard(tzasc400 &tzc RELOCO_LIFETIMEBOUND, device target, unsigned filter = 0) noexcept
      : tzc_(&tzc), target_(target), filter_(filter) {}

  /** @brief The guard as a mappable device; window size is the target's. */
  [[nodiscard]] device as_device(const char *RELOCO_STATIC_STR name = nullptr) & noexcept RELOCO_LIFETIMEBOUND {
    return device(&guard_ops, this, target_.size(), name);
  }

private:
  // NOLINTBEGIN(reloco-no-raw-pointer): device_ops signature
  static bus_status guard_access(void *ctx, std::uint64_t offset, txn *t) noexcept {
    auto &g = *static_cast<tzasc400_guard *>(ctx);
    switch (g.tzc_->check(*t, g.filter_)) {
    case tz_verdict::allow:
      return g.target_.access(offset, t);
    case tz_verdict::block_silent:
      if (!t->write)
        t->data = 0;
      return bus_status::ok;
    case tz_verdict::block_error:
      break;
    }
    return bus_status::denied;
  }
  static void guard_reset(void *ctx) noexcept { static_cast<tzasc400_guard *>(ctx)->target_.reset(); }
  static constexpr device_ops guard_ops{&guard_access, &guard_reset};

  tzasc400 *tzc_ = nullptr;
  // NOLINTEND(reloco-no-raw-pointer)
  device target_;
  unsigned filter_ = 0;
};

} // namespace structo::sim
