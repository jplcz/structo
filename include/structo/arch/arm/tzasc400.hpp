// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file tzasc400.hpp
 * @brief `structo::arch::arm::tzasc400`: a driver for the Arm CoreLink TZC-400 TrustZone Address Space
 * Controller ("TZASC-400"), plus the register map (`structo::arch::arm::tzc400`) shared with any model of the
 * same layout (e.g. the `structo::sim` simulator block).
 *
 * The TZC-400 sits in front of a memory controller and filters every transaction by address *region*. Up to
 * four independent *filter* units (one per memory port) each apply the same region table; region 0 is the
 * always-on *background* region that covers the whole address space, regions 1..8 are programmable windows
 * (32 KiB granule) that override it, the highest-numbered matching region winning. A region grants
 *  - **secure** accesses: read and/or write, via `region_sec`;
 *  - **non-secure** accesses: per NSAID (a 4-bit non-secure access id from the master), read and write enable masks.
 *
 * A blocked transaction is recorded in its filter's fail registers, raises that filter's bit in `INT_STATUS`
 * (a second failure before the first is cleared only sets the *overrun* bit), and is answered according to
 * `ACTION`: with a bus error and/or the TZC interrupt output, or silently as read-as-zero / write-ignored.
 *
 * The driver talks to the register window through a caller-supplied `io_space_ref<device_io_space>` -- an
 * `mmio_space_backend` on real hardware, or a simulator mapping under QEMU -- so it is chip-model agnostic.
 *
 * @code
 * structo::mmio_space_backend backend(tzc_window, 0x1000);         // the TZC-400's 4 KiB register page
 * structo::io_space_ref<structo::device_io_space> regs(backend);
 * structo::arch::arm::tzasc400 tzc(regs);                          // base 0: the page is the whole space
 *
 * auto info = tzc.probe();                                         // reads BUILD_CONFIG: filters/regions/width
 *
 * // Background region 0: secure world may read+write everything, non-secure NSAIDs get no access by default.
 * (void)tzc.try_configure_background(structo::arch::arm::tzc400::region_sec::read_write, 0, 0);
 *
 * // Region 1: 1 MiB of DRAM at 0x8000'0000 that NSAID 0 and 1 may read and write; secure world may too.
 * structo::arch::arm::tzc400::region_config nsdram;
 * nsdram.base = 0x8000'0000;                 // inclusive start; multiple of 32 KiB
 * nsdram.size = 0x10'0000;                   // bytes; multiple of 32 KiB, non-zero
 * nsdram.secure = structo::arch::arm::tzc400::region_sec::read_write;
 * nsdram.nsaid_read = 0b11;                  // bit n = NSAID n may read
 * nsdram.nsaid_write = 0b11;                 // bit n = NSAID n may write
 * nsdram.filters = 0xf;                      // apply to filters 0..3 (clamped to those the chip has)
 * (void)tzc.try_configure_region(1, nsdram);
 *
 * // Violations: answer with a bus error and raise the interrupt; then open the gates.
 * (void)tzc.try_set_action(structo::arch::arm::tzc400::action::error_interrupt);
 * (void)tzc.try_set_gate(0xf);               // bit n opens filter n
 *
 * // In the TZC interrupt handler:
 * auto status = tzc.try_interrupt_status();  // bit n = filter n has a recorded failure
 * auto fail = tzc.try_read_failure(0);       // address, direction, security, master id of the first failure
 * (void)tzc.try_clear_interrupts(0xf);       // clears status + overrun and re-arms the fail registers
 * @endcode
 *
 * ## Validation
 *
 * Like `uart_pl011.hpp`, the driver is validated by compiling it plus end-to-end against the `structo::sim`
 * `tzasc400` block (tests/test_sim_tz.cpp), which implements the same register map.
 */

#include "../../io_space_ref.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::arch::arm::tzc400 {

// Register byte offsets (Arm DDI 0504, TZC-400 TRM).
inline constexpr std::uint32_t reg_build_config = 0x000;
inline constexpr std::uint32_t reg_action = 0x004;
inline constexpr std::uint32_t reg_gate_keeper = 0x008;
inline constexpr std::uint32_t reg_speculation_ctrl = 0x00c;
inline constexpr std::uint32_t reg_int_status = 0x010;
inline constexpr std::uint32_t reg_int_clear = 0x014;
inline constexpr std::uint32_t reg_fail_base = 0x020; ///< Filter n: `reg_fail_base + n * fail_stride`.
inline constexpr std::uint32_t fail_stride = 0x10;
inline constexpr std::uint32_t reg_region_base = 0x100; ///< Region r: `reg_region_base + r * region_stride`.
inline constexpr std::uint32_t region_stride = 0x20;
inline constexpr std::uint32_t reg_periph_id4 = 0xfd0; ///< PID4..PID7 then PID0..PID3 then CID0..CID3, 4 bytes apart.

inline constexpr unsigned max_filters = 4;
inline constexpr unsigned max_regions = 9; ///< Region 0 (background) plus 8 programmable ones.
inline constexpr std::uint32_t granule = 0x8000; ///< Region base/size granularity (32 KiB).

/** @brief Offsets of the per-filter fail registers. */
enum class fail_reg : std::uint32_t { address_low = 0x0, address_high = 0x4, control = 0x8, id = 0xc };
/** @brief Offsets of the per-region registers. */
enum class region_reg : std::uint32_t {
  base_low = 0x00,
  base_high = 0x04,
  top_low = 0x08,
  top_high = 0x0c,
  attributes = 0x10,
  id_access = 0x14,
};

[[nodiscard]] constexpr std::uint32_t fail_offset(unsigned filter, fail_reg r) noexcept {
  return reg_fail_base + filter * fail_stride + static_cast<std::uint32_t>(r);
}
[[nodiscard]] constexpr std::uint32_t region_offset(unsigned region, region_reg r) noexcept {
  return reg_region_base + region * region_stride + static_cast<std::uint32_t>(r);
}

// BUILD_CONFIG fields.
inline constexpr unsigned build_nr_shift = 0;  ///< Number of regions including region 0, minus one (5 bits).
inline constexpr unsigned build_aw_shift = 8;  ///< Address width, minus one (6 bits).
inline constexpr unsigned build_nf_shift = 24; ///< Number of filters, minus one (2 bits).

// GATE_KEEPER: request in [3:0] (1 = open), status in [19:16].
inline constexpr unsigned gate_status_shift = 16;

// INT_STATUS: failed-filter bits in [3:0], overrun bits in [19:16].
inline constexpr unsigned int_overrun_shift = 16;

// FAIL_CONTROL bits.
inline constexpr unsigned fail_priv_bit = 20;
inline constexpr unsigned fail_ns_bit = 21;
inline constexpr unsigned fail_write_bit = 24;

// Region ATTRIBUTES: filter enables in [3:0], secure permissions in [31:30].
inline constexpr std::uint32_t attr_filter_mask = 0xf;
inline constexpr unsigned attr_sec_shift = 30;
// ID_ACCESS: NSAID read enables in [15:0], write enables in [31:16].
inline constexpr unsigned id_write_shift = 16;

/** @brief Secure-world permission of a region (`ATTRIBUTES[31:30]`: bit 30 = read, bit 31 = write). */
enum class region_sec : std::uint8_t { none = 0, read = 1, write = 2, read_write = 3 };

/** @brief Reaction to a blocked transaction (`ACTION[1:0]`: bit 0 = bus error, bit 1 = interrupt). */
enum class action : std::uint8_t { none = 0, error = 1, interrupt = 2, error_interrupt = 3 };

/** @brief What `BUILD_CONFIG` says the controller implements. */
struct RELOCO_COPYABLE info {
  unsigned filters = 0;       ///< 1..4.
  unsigned regions = 0;       ///< Including region 0.
  unsigned address_width = 0; ///< Address bits, 1..64.
};

/** @brief One programmable region (1..8); see the file comment for an annotated example. */
struct RELOCO_COPYABLE region_config {
  std::uint64_t base = 0;       ///< Inclusive start; multiple of `granule`.
  std::uint64_t size = 0;       ///< Bytes; non-zero multiple of `granule`.
  region_sec secure = region_sec::none;
  std::uint16_t nsaid_read = 0;  ///< Bit n: NSAID n may read.
  std::uint16_t nsaid_write = 0; ///< Bit n: NSAID n may write.
  std::uint8_t filters = 0xf;    ///< Bit n: region applies to filter n.
};

/** @brief First recorded failure of one filter, from its fail registers. */
struct RELOCO_COPYABLE failure {
  std::uint64_t address = 0;
  bool write = false;
  bool non_secure = false;
  bool privileged = false;
  std::uint32_t id = 0; ///< `FAIL_ID`: the initiator's AXI id.
};

} // namespace structo::arch::arm::tzc400

namespace structo::arch::arm {

/**
 * @brief Driver for a TZC-400 register window bound to a caller-supplied `io_space_ref<device_io_space>`.
 * Call `probe()` first: region/filter indices are validated against `BUILD_CONFIG`.
 */
class RELOCO_POINTER tzasc400 {
public:
  /** @brief Binds to @p regs; @p base is the byte offset of the TZC-400 page in @p regs's address space. */
  explicit tzasc400(structo::io_space_ref<structo::device_io_space> regs, std::uint64_t base = 0) noexcept
      : regs_(regs), base_(base) {}

  /** @brief Reads `BUILD_CONFIG` and caches/returns the implemented filter/region counts. */
  [[nodiscard]] reloco::result<tzc400::info> probe() noexcept {
    const auto bc = read_reg(tzc400::reg_build_config);
    if (!bc)
      return reloco::unexpected(bc.error());
    tzc400::info i;
    i.regions = ((*bc >> tzc400::build_nr_shift) & 0x1fu) + 1;
    i.address_width = ((*bc >> tzc400::build_aw_shift) & 0x3fu) + 1;
    i.filters = ((*bc >> tzc400::build_nf_shift) & 0x3u) + 1;
    info_ = i;
    probed_ = true;
    return i;
  }

  /** @brief The cached result of `probe()`; `invalid_state` before it. */
  [[nodiscard]] reloco::result<tzc400::info> try_info() const noexcept {
    if (!probed_)
      return reloco::unexpected(reloco::error::invalid_state);
    return info_;
  }

  /** @brief Selects the reaction to blocked transactions. */
  [[nodiscard]] reloco::result<void> try_set_action(tzc400::action a) noexcept {
    return write_reg(tzc400::reg_action, static_cast<std::uint32_t>(a));
  }

  /** @brief Opens the filters in @p open_mask (bit n = filter n) and closes the others. A closed gate blocks
   * every access through that filter. Returns `invalid_state` if the hardware did not follow (status != request). */
  [[nodiscard]] reloco::result<void> try_set_gate(std::uint32_t open_mask) noexcept {
    if (const auto r = write_reg(tzc400::reg_gate_keeper, open_mask & 0xfu); !r)
      return r;
    const auto gk = read_reg(tzc400::reg_gate_keeper);
    if (!gk)
      return reloco::unexpected(gk.error());
    if (((*gk >> tzc400::gate_status_shift) & 0xfu) != (open_mask & 0xfu))
      return reloco::unexpected(reloco::error::invalid_state);
    return {};
  }

  /** @brief Open-status bits (bit n = filter n is open). */
  [[nodiscard]] reloco::result<std::uint32_t> try_gate_status() noexcept {
    const auto gk = read_reg(tzc400::reg_gate_keeper);
    if (!gk)
      return reloco::unexpected(gk.error());
    return (*gk >> tzc400::gate_status_shift) & 0xfu;
  }

  /** @brief Disables speculative reads and/or writes (`SPECULATION_CTRL`). */
  [[nodiscard]] reloco::result<void> try_set_speculation(bool disable_read, bool disable_write) noexcept {
    return write_reg(tzc400::reg_speculation_ctrl, (disable_read ? 1u : 0u) | (disable_write ? 2u : 0u));
  }

  /** @brief Programs background region 0: secure permission @p secure and NSAID read/write masks. Region 0
   * covers the whole address space on all filters; only its permissions are programmable. */
  [[nodiscard]] reloco::result<void> try_configure_background(tzc400::region_sec secure, std::uint16_t nsaid_read,
                                                              std::uint16_t nsaid_write) noexcept {
    if (const auto r = write_region(0, tzc400::region_reg::id_access, pack_ids(nsaid_read, nsaid_write)); !r)
      return r;
    return write_region(0, tzc400::region_reg::attributes,
                        tzc400::attr_filter_mask | (static_cast<std::uint32_t>(secure) << tzc400::attr_sec_shift));
  }

  /** @brief Programs and enables region @p region (1..regions-1). `invalid_state` before `probe()`,
   * `out_of_range` for a bad index, `invalid_argument` for a misaligned/empty/wrapping range. */
  [[nodiscard]] reloco::result<void> try_configure_region(unsigned region, const tzc400::region_config &cfg) noexcept {
    if (!probed_)
      return reloco::unexpected(reloco::error::invalid_state);
    if (region == 0 || region >= info_.regions)
      return reloco::unexpected(reloco::error::out_of_range);
    if (cfg.size == 0 || (cfg.base % tzc400::granule) != 0 || (cfg.size % tzc400::granule) != 0 ||
        cfg.size - 1 > UINT64_MAX - cfg.base)
      return reloco::unexpected(reloco::error::invalid_argument);
    const std::uint64_t top = cfg.base + (cfg.size - 1);
    const std::uint32_t filters = cfg.filters & ((1u << info_.filters) - 1u);
    // Disable first so a half-programmed region never matches.
    if (const auto r = write_region(region, tzc400::region_reg::attributes, 0); !r)
      return r;
    if (const auto r = write_region(region, tzc400::region_reg::base_low, lo32(cfg.base)); !r)
      return r;
    if (const auto r = write_region(region, tzc400::region_reg::base_high, hi32(cfg.base)); !r)
      return r;
    if (const auto r = write_region(region, tzc400::region_reg::top_low, lo32(top)); !r)
      return r;
    if (const auto r = write_region(region, tzc400::region_reg::top_high, hi32(top)); !r)
      return r;
    if (const auto r = write_region(region, tzc400::region_reg::id_access, pack_ids(cfg.nsaid_read, cfg.nsaid_write));
        !r)
      return r;
    return write_region(region, tzc400::region_reg::attributes,
                        filters | (static_cast<std::uint32_t>(cfg.secure) << tzc400::attr_sec_shift));
  }

  /** @brief Disables region @p region (1..regions-1); the background region then decides. */
  [[nodiscard]] reloco::result<void> try_disable_region(unsigned region) noexcept {
    if (!probed_)
      return reloco::unexpected(reloco::error::invalid_state);
    if (region == 0 || region >= info_.regions)
      return reloco::unexpected(reloco::error::out_of_range);
    return write_region(region, tzc400::region_reg::attributes, 0);
  }

  /** @brief `INT_STATUS[3:0]`: bit n = filter n recorded a failure. */
  [[nodiscard]] reloco::result<std::uint32_t> try_interrupt_status() noexcept {
    const auto v = read_reg(tzc400::reg_int_status);
    if (!v)
      return reloco::unexpected(v.error());
    return *v & 0xfu;
  }

  /** @brief `INT_STATUS[19:16]`: bit n = filter n saw another failure while its first was still pending. */
  [[nodiscard]] reloco::result<std::uint32_t> try_overrun_status() noexcept {
    const auto v = read_reg(tzc400::reg_int_status);
    if (!v)
      return reloco::unexpected(v.error());
    return (*v >> tzc400::int_overrun_shift) & 0xfu;
  }

  /** @brief Clears status and overrun of the filters in @p mask (bit n = filter n), re-arming their fail registers. */
  [[nodiscard]] reloco::result<void> try_clear_interrupts(std::uint32_t mask) noexcept {
    return write_reg(tzc400::reg_int_clear, mask & 0xfu);
  }

  /** @brief Reads filter @p filter's fail registers. `out_of_range` for a bad index, `invalid_state` before
   * `probe()`. Only meaningful while its `INT_STATUS` bit is set. */
  [[nodiscard]] reloco::result<tzc400::failure> try_read_failure(unsigned filter) noexcept {
    if (!probed_)
      return reloco::unexpected(reloco::error::invalid_state);
    if (filter >= info_.filters)
      return reloco::unexpected(reloco::error::out_of_range);
    const auto lo = read_reg(tzc400::fail_offset(filter, tzc400::fail_reg::address_low));
    const auto hi = read_reg(tzc400::fail_offset(filter, tzc400::fail_reg::address_high));
    const auto ctl = read_reg(tzc400::fail_offset(filter, tzc400::fail_reg::control));
    const auto id = read_reg(tzc400::fail_offset(filter, tzc400::fail_reg::id));
    if (!lo)
      return reloco::unexpected(lo.error());
    if (!hi)
      return reloco::unexpected(hi.error());
    if (!ctl)
      return reloco::unexpected(ctl.error());
    if (!id)
      return reloco::unexpected(id.error());
    tzc400::failure f;
    f.address = (static_cast<std::uint64_t>(*hi) << 32) | *lo;
    f.write = ((*ctl >> tzc400::fail_write_bit) & 1u) != 0;
    f.non_secure = ((*ctl >> tzc400::fail_ns_bit) & 1u) != 0;
    f.privileged = ((*ctl >> tzc400::fail_priv_bit) & 1u) != 0;
    f.id = *id;
    return f;
  }

  /** @brief The 32-bit peripheral id from PID0..PID3 (part number in bits [11:0]; 0x460 for the TZC-400). */
  [[nodiscard]] reloco::result<std::uint32_t> try_peripheral_id() noexcept {
    std::uint32_t id = 0;
    for (unsigned i = 0; i < 4; ++i) {
      const auto b = read_reg(tzc400::reg_periph_id4 + 16 + i * 4);
      if (!b)
        return reloco::unexpected(b.error());
      id |= (*b & 0xffu) << (i * 8);
    }
    return id;
  }

private:
  [[nodiscard]] static constexpr std::uint32_t lo32(std::uint64_t v) noexcept {
    return static_cast<std::uint32_t>(v & 0xffff'ffffu);
  }
  [[nodiscard]] static constexpr std::uint32_t hi32(std::uint64_t v) noexcept {
    return static_cast<std::uint32_t>((v >> 32) & 0xffff'ffffu);
  }
  [[nodiscard]] static constexpr std::uint32_t pack_ids(std::uint16_t rd, std::uint16_t wr) noexcept {
    return static_cast<std::uint32_t>(rd) | (static_cast<std::uint32_t>(wr) << tzc400::id_write_shift);
  }

  [[nodiscard]] reloco::result<void> write_region(unsigned region, tzc400::region_reg r, std::uint32_t v) noexcept {
    return write_reg(tzc400::region_offset(region, r), v);
  }
  [[nodiscard]] reloco::result<void> write_reg(std::uint32_t offset, std::uint32_t value) noexcept {
    return regs_.write(structo::io_address<std::uint32_t, structo::device_io_space>{base_ + offset}, value);
  }
  [[nodiscard]] reloco::result<std::uint32_t> read_reg(std::uint32_t offset) noexcept {
    return regs_.read(structo::io_address<std::uint32_t, structo::device_io_space>{base_ + offset});
  }

  structo::io_space_ref<structo::device_io_space> regs_;
  std::uint64_t base_{};
  tzc400::info info_{};
  bool probed_ = false;
};

} // namespace structo::arch::arm
