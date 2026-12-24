// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file fp_context.hpp
 * @brief Arch-neutral building blocks for a floating-point/SIMD register file's save/restore policy, composed into
 * the `Traits` that `structo::arch::lazy_context_switcher` and `structo::hypervisor::vcpu_entry_guard` take.
 *
 * Every architecture's FP unit splits into the same three small parts, each its own block so it can be tested on
 * the host and swapped for a fake when testing what is built on it:
 *
 * - a **gate** (`fp_field_gate`): one field of one control register that lets FP instructions run (AArch64
 *   `CPACR_EL1.FPEN`, AArch32 `FPEXC.EN`, RISC-V `sstatus.FS`). Its decisions (`enabled_in`, `with_enabled`,
 *   `with_disabled`) are pure functions of a register value; `is_enabled()`/`enable()`/`disable()` only read the
 *   register, apply one of them and write it back.
 * - a **bank**: the data registers (`V0`-`V31`, `D0`-`D31`, `F0`-`F31`) as a `state_type` array, moved by the
 *   architecture's store/load instructions in `save(state_type &)`/`restore(const state_type &)`. The only block
 *   with assembly; its layout is checked everywhere.
 * - a **status set** (`fp_sysreg_set<Regs...>`): the status/control registers saved beside the bank (`FPSR`/
 *   `FPCR`, `FPSCR`, `FCSR`), each a register value type with static `read()` and `write()`.
 *
 * `fp_regs<Gate, Bank, Status>` composes them into the register-level half of the `lazy_context` `Traits`
 * contract (`state_type`, `is_enabled()`, `enable()`, `disable()`, `save_context()`, `restore_context()`), and
 * `fp_vcpu_traits<Regs>` adapts any such composition to `vcpu_entry_guard`'s `save()`/`restore()`. A block's
 * hardware functions are members of class templates, instantiated only when called: on a host build the
 * compositions and their layouts compile, and only calling into a real register needs the target.
 *
 * @code
 * // A complete lazy_context Traits: the per-arch composition plus residency tracking.
 * struct my_fpsimd_traits : structo::arch::arm64::fpsimd_regs,
 *                           structo::arch::static_per_cpu_storage<8, void, std::size_t> {};
 * using fpsimd_switcher = structo::arch::lazy_context_switcher<my_fpsimd_traits>;
 * @endcode
 */

#include <cstdint>
#include <reloco/lifetime.hpp>
#include <tuple>
#include <type_traits>

namespace structo::arch {

/** @brief How a gate field's value reads as "FP instructions run". */
enum class fp_gate_match : std::uint8_t {
  exact,      ///< Only the `On` value (AArch64 `FPEN == 0b11`: `0b01` still traps EL0).
  any_but_off ///< Any value but `Off` (RISC-V `FS`: Initial, Clean and Dirty all run).
};

/**
 * @brief The gate block: field `Field` (a `pte_bit_field`) of control register `Reg` enables the FP unit at
 * `On` and traps it at `Off`.
 *
 * `Reg` is a register value type: a `raw` integer member, and for the hardware functions static `read()` and a
 * `write()` member (the generated `sysreg_raw` types, or a test's fake).
 */
template <typename Reg, typename Field, std::uint64_t On, std::uint64_t Off, fp_gate_match Match = fp_gate_match::exact>
struct fp_field_gate {
  using register_type = Reg;
  using raw_type = decltype(Reg{}.raw);

  static_assert(On != Off, "a gate needs distinct enabled and disabled values");
  static_assert(On <= Field::value_mask() && Off <= Field::value_mask(), "gate values must fit the field");

  /** @brief Whether @p reg lets FP instructions run. */
  [[nodiscard]] static constexpr bool enabled_in(const Reg &reg) noexcept {
    const auto value = static_cast<std::uint64_t>(Field::get(reg.raw));
    return Match == fp_gate_match::exact ? value == On : value != Off;
  }

  /** @brief @p reg with the field set to `On`, every other bit kept. */
  [[nodiscard]] static constexpr Reg with_enabled(Reg reg) noexcept {
    reg.raw = Field::set(reg.raw, static_cast<raw_type>(On));
    return reg;
  }

  /** @brief @p reg with the field set to `Off`, every other bit kept. */
  [[nodiscard]] static constexpr Reg with_disabled(Reg reg) noexcept {
    reg.raw = Field::set(reg.raw, static_cast<raw_type>(Off));
    return reg;
  }

  [[nodiscard]] static bool is_enabled() noexcept { return enabled_in(Reg::read()); }
  static void enable() noexcept {
    RELOCO_UNSAFE("the FP access trap only decides whether FP instructions fault: no memory changes value") {
      with_enabled(Reg::read()).write();
    }
  }
  static void disable() noexcept {
    RELOCO_UNSAFE("the FP access trap only decides whether FP instructions fault: no memory changes value") {
      with_disabled(Reg::read()).write();
    }
  }
};

/**
 * @brief The status block: registers `Regs...` saved and restored by value, in order (restored in the same
 * order). Each is a distinct register value type with static `read()` and a `write()` member.
 */
template <typename... Regs> struct fp_sysreg_set {
  using state_type = std::tuple<Regs...>;

  static void save(state_type &state) noexcept { ((std::get<Regs>(state) = Regs::read()), ...); }
  static void restore(const state_type &state) noexcept { (std::get<Regs>(state).write(), ...); }
};

/**
 * @brief The register-level half of `lazy_context`'s `Traits` for one FP unit: `Gate`'s enable latch, then
 * `Bank`'s data registers and `Status`'s registers as one `state_type`.
 *
 * `save_context()` stores the bank before reading the status registers, and `restore_context()` loads the bank
 * before writing them, so a status write (a rounding mode, a cumulative flag) is the last word, as the unit left
 * it. Both need the gate open, as the switcher calls them.
 */
template <typename Gate, typename Bank, typename Status> struct fp_regs {
  using gate_type = Gate;
  using bank_type = Bank;
  using status_type = Status;

  struct state_type {
    typename Bank::state_type bank{};
    typename Status::state_type status{};
  };

  [[nodiscard]] static bool is_enabled() noexcept { return Gate::is_enabled(); }
  static void enable() noexcept { Gate::enable(); }
  static void disable() noexcept { Gate::disable(); }

  static void save_context(state_type &state) noexcept {
    Bank::save(state.bank);
    Status::save(state.status);
  }

  static void restore_context(const state_type &state) noexcept {
    Bank::restore(state.bank);
    Status::restore(state.status);
  }
};

/**
 * @brief `structo::hypervisor::vcpu_entry_guard<Traits>` (and `world_switch_guard<Traits>`) adapter switching an
 * `fp_regs` composition directly on every entry/exit: assumes the gate is already open for the whole of guest
 * execution, and only saves/restores the state, with no lazy trap-and-restore step.
 */
template <typename Regs> struct fp_vcpu_traits {
  using state_type = typename Regs::state_type;

  [[nodiscard]] static state_type save() noexcept {
    state_type state{};
    Regs::save_context(state);
    return state;
  }

  static void restore(const state_type &state) noexcept { Regs::restore_context(state); }
};

} // namespace structo::arch
