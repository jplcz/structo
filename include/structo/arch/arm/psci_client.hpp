// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file psci_client.hpp
 * @brief `structo::arch::arm::psci_client<Conduit>`: calls the firmware's PSCI (Arm DEN0022) from a kernel, 32-bit or
 * 64-bit: CPUs on and off, idle states, suspend, reset and power off. The other side, which answers such calls, has
 * `hypervisor/arm_psci.hpp`.
 *
 * @code
 * structo::arch::arm::psci_client<structo::arch::arm::hvc_conduit> psci; // smc_conduit: the device tree's "method"
 * RELOCO_RETURN_IF_ERROR(psci.cpu_on(target_mpidr, entry_phys, context));
 * RELOCO_RETURN_IF_ERROR(psci.cpu_suspend(states[s].parameter, resume_phys, context)); // see power/cpu_idle.hpp
 * @endcode
 */

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <structo/hypervisor/arm_psci.hpp>

#include <cstdint>

namespace structo::arch::arm {

#if defined(__aarch64__) || defined(__arm__)
namespace detail {
template <bool Hvc>
[[nodiscard]] inline std::uintptr_t smccc_call(std::uint32_t function, std::uintptr_t a, std::uintptr_t b,
                                               std::uintptr_t c) noexcept {
  RELOCO_UNSAFE("a call to the firmware, which leaves memory alone but for what the PSCI function is about") {
#if defined(__aarch64__)
    register std::uint64_t x0 asm("x0") = function;
    register std::uint64_t x1 asm("x1") = a;
    register std::uint64_t x2 asm("x2") = b;
    register std::uint64_t x3 asm("x3") = c;
    // Before SMCCC 1.1 the callee may change x4 to x17.
#define STRUCTO_DETAIL_SMCCC_CLOBBERS                                                                                  \
  "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory", "cc"
    if constexpr (Hvc)
      asm volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::STRUCTO_DETAIL_SMCCC_CLOBBERS);
    else
      asm volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::STRUCTO_DETAIL_SMCCC_CLOBBERS);
#undef STRUCTO_DETAIL_SMCCC_CLOBBERS
    return static_cast<std::uintptr_t>(x0);
#else
    register std::uint32_t r0 asm("r0") = function;
    register std::uint32_t r1 asm("r1") = a;
    register std::uint32_t r2 asm("r2") = b;
    register std::uint32_t r3 asm("r3") = c;
    if constexpr (Hvc)
      asm volatile(".arch_extension virt\n\thvc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)::"ip", "memory", "cc");
    else
      asm volatile(".arch_extension sec\n\tsmc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)::"ip", "memory", "cc");
    return r0;
#endif
  }
}
} // namespace detail

/** @brief Calls through the hypervisor. */
struct hvc_conduit {
  [[nodiscard]] static std::uintptr_t call(std::uint32_t function, std::uintptr_t a, std::uintptr_t b,
                                           std::uintptr_t c) noexcept {
    return detail::smccc_call<true>(function, a, b, c);
  }
};
/** @brief Calls the secure monitor. */
struct smc_conduit {
  [[nodiscard]] static std::uintptr_t call(std::uint32_t function, std::uintptr_t a, std::uintptr_t b,
                                           std::uintptr_t c) noexcept {
    return detail::smccc_call<false>(function, a, b, c);
  }
};
#endif

/** @brief What `psci_client::affinity_info` says about a CPU. */
enum class psci_affinity_state : std::uint8_t { on = 0, off = 1, on_pending = 2 };

/** @brief @tparam Conduit `hvc_conduit`, `smc_conduit`, or a stand-in with the same `call`. */
template <typename Conduit> class psci_client {
public:
  using function = hypervisor::psci_function;

  [[nodiscard]] static hypervisor::psci_version version() noexcept {
    return hypervisor::decode_psci_version(static_cast<std::uint32_t>(raw(function::version)));
  }
  /** @brief Whether the firmware (PSCI 1.0) has @p f. */
  [[nodiscard]] static bool has(function f) noexcept { return code_of(raw(function::features, id(f))) >= 0; }

  /** @brief Turns on the CPU with the affinity bits @p mpidr of its MPIDR. It starts at the physical address
   * @p entry, MMU off, with @p context in its first register. `error::already_exists` if it is on. */
  [[nodiscard]] static reloco::result<void> cpu_on(std::uintptr_t mpidr, std::uintptr_t entry,
                                                   std::uintptr_t context) noexcept {
    return done(raw(function::cpu_on, mpidr, entry, context));
  }
  /** @brief Turns off the CPU that calls. Returns only if that is not allowed. */
  [[nodiscard]] static reloco::result<void> cpu_off() noexcept { return done(raw(function::cpu_off)); }
  [[nodiscard]] static reloco::result<psci_affinity_state> affinity_info(std::uintptr_t mpidr,
                                                                         std::uint32_t level = 0) noexcept {
    const std::uintptr_t r = raw(function::affinity_info, mpidr, level);
    if (code_of(r) < 0)
      return reloco::unexpected(error_of(r));
    return static_cast<psci_affinity_state>(r & 3);
  }

  /**
   * @brief Puts the CPU that calls into the idle state @p power_state, until an interrupt is pending.
   *
   * It returns from a standby or retention state, and from a power-down state that was left at once. Otherwise the
   * CPU goes on at the physical address @p entry, MMU off, with @p context in its first register: save its registers
   * and write back its caches first.
   */
  [[nodiscard]] static reloco::result<void> cpu_suspend(std::uint32_t power_state, std::uintptr_t entry = 0,
                                                        std::uintptr_t context = 0) noexcept {
    return done(raw(function::cpu_suspend, power_state, entry, context));
  }
  /** @brief Suspends the machine to RAM (PSCI 1.0). All other CPUs must be off; goes on as `cpu_suspend` does. */
  [[nodiscard]] static reloco::result<void> system_suspend(std::uintptr_t entry, std::uintptr_t context) noexcept {
    return done(raw(function::system_suspend, entry, context));
  }
  /** @brief Return only if the firmware does not do it. */
  static void system_off() noexcept { (void)raw(function::system_off); }
  static void system_reset() noexcept { (void)raw(function::system_reset); }

  /** @brief Whether @p power_state loses the CPU's registers. In the format of PSCI 0.2, or the extended one that
   * `features(cpu_suspend)` announces in bit 1. */
  [[nodiscard]] static constexpr bool is_power_down(std::uint32_t power_state, bool extended = false) noexcept {
    return (power_state & (extended ? 1U << 30 : 1U << 16)) != 0;
  }

private:
  [[nodiscard]] static constexpr std::uint32_t id(function f) noexcept {
    return hypervisor::encode_psci_function_id(f, sizeof(std::uintptr_t) == 8 &&
                                                          hypervisor::psci_function_has_smc64_variant(f)
                                                      ? hypervisor::smccc_convention::smc64
                                                      : hypervisor::smccc_convention::smc32);
  }
  [[nodiscard]] static std::uintptr_t raw(function f, std::uintptr_t a = 0, std::uintptr_t b = 0,
                                          std::uintptr_t c = 0) noexcept {
    return Conduit::call(id(f), a, b, c);
  }
  /** The answer is 32 bits wide for functions without a 64-bit form. */
  [[nodiscard]] static std::int32_t code_of(std::uintptr_t r) noexcept {
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(r & 0xFFFF'FFFFU));
  }
  [[nodiscard]] static reloco::error error_of(std::uintptr_t r) noexcept {
    using hypervisor::psci_return_code;
    switch (static_cast<psci_return_code>(code_of(r))) {
    case psci_return_code::not_supported:
      return reloco::error::unsupported_operation;
    case psci_return_code::invalid_parameters:
    case psci_return_code::invalid_address:
      return reloco::error::invalid_argument;
    case psci_return_code::denied:
    case psci_return_code::disabled:
      return reloco::error::permission_denied;
    case psci_return_code::already_on:
      return reloco::error::already_exists;
    case psci_return_code::on_pending:
      return reloco::error::operation_in_progress;
    case psci_return_code::not_present:
      return reloco::error::no_such_device;
    case psci_return_code::internal_failure:
    case psci_return_code::success:
      break;
    }
    return reloco::error::io_error;
  }
  [[nodiscard]] static reloco::result<void> done(std::uintptr_t r) noexcept {
    if (code_of(r) != 0)
      return reloco::unexpected(error_of(r));
    return {};
  }
};

} // namespace structo::arch::arm
