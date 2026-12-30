// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board_riscv.hpp
 * @brief Idle states and the second hart of a RISC-V virt board in S-mode, through OpenSBI.
 */

#include "platform.hpp"

#include <structo/arch/riscv/sbi.hpp>
#include <structo/power/cpu_idle.hpp>

#include <reloco/array.hpp>

#include <cstdint>

extern "C" {
void second_entry();
void resume_entry();
[[gnu::returns_twice]] int save_registers(unsigned long *to);
extern unsigned char __second_stack_top[];
void test_fault(unsigned long cause, unsigned long at) {
  rt::print("  fault ");
  rt::print_hex(cause);
  rt::print(" at ");
  rt::print_hex(at);
  rt::print("\n");
  platform::exit(4);
}
}

namespace board {

namespace sbi = structo::riscv::sbi;

struct ecall_backend {
  sbi::sbiret call(std::uint32_t eid, std::uint32_t fid, std::uint64_t a0, std::uint64_t a1, std::uint64_t a2,
                   std::uint64_t a3, std::uint64_t a4, std::uint64_t a5) noexcept {
    register unsigned long r0 asm("a0") = static_cast<unsigned long>(a0);
    register unsigned long r1 asm("a1") = static_cast<unsigned long>(a1);
    register unsigned long r2 asm("a2") = static_cast<unsigned long>(a2);
    register unsigned long r3 asm("a3") = static_cast<unsigned long>(a3);
    register unsigned long r4 asm("a4") = static_cast<unsigned long>(a4);
    register unsigned long r5 asm("a5") = static_cast<unsigned long>(a5);
    register unsigned long r6 asm("a6") = fid;
    register unsigned long r7 asm("a7") = eid;
    asm volatile("ecall" : "+r"(r0), "+r"(r1) : "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r6), "r"(r7) : "memory");
    return {static_cast<long>(r0), static_cast<long>(r1)};
  }
};
inline sbi::client<ecall_backend> firmware{ecall_backend{}};
inline unsigned long other = 0;

inline bool begin(unsigned long hart) noexcept {
  other = 1 - hart;
  return firmware.probe_extension(sbi::eid_hsm).value_or(false) &&
         firmware.probe_extension(sbi::eid_time).value_or(false);
}

inline std::uint64_t now_us() noexcept { return platform::counter() / 10; }
inline constexpr unsigned long timer_interrupt = 1ul << 5;
inline void wake_in(std::uint32_t us) noexcept {
  (void)firmware.set_timer(platform::counter() + std::uint64_t{us} * 10);
  platform::sie_set(timer_interrupt);
}
inline void woke() noexcept {
  platform::sie_clear(timer_interrupt);
  (void)firmware.set_timer(~std::uint64_t{0});
}

inline constexpr reloco::array<structo::power::idle_state, 3> known{
    {{"wfi", 1'000, 1'000},
     {"SBI retentive", 10'000, 200'000, sbi::suspend_default_retentive},
     {"SBI non-retentive", 100'000, 1'000'000, sbi::suspend_default_non_retentive, false, true}}};
inline reloco::span<const structo::power::idle_state> states() noexcept { return known; }

inline unsigned long saved[15];
inline bool enter(const structo::power::idle_state &s) noexcept {
  asm volatile("fence rw, rw" ::: "memory");
  if (s.exit_latency_ns == 1'000) {
    asm volatile("wfi" ::: "memory");
    return true;
  }
  if (!s.loses_context)
    return firmware.hart_suspend(s.parameter).has_value();
  if (save_registers(saved) != 0) {
    platform::sie_set(timer_interrupt);
    return true;
  }
  (void)firmware.hart_suspend(s.parameter, reinterpret_cast<unsigned long>(&resume_entry),
                              reinterpret_cast<unsigned long>(&saved[0]));
  return false; // It must not come back here.
}

inline bool start_second() noexcept {
  return firmware
      .hart_start(other, reinterpret_cast<unsigned long>(&second_entry),
                  reinterpret_cast<unsigned long>(&__second_stack_top[0]))
      .has_value();
}
inline void stop_this() noexcept { (void)firmware.hart_stop(); }
inline bool second_is_off() noexcept {
  return firmware.hart_get_status(other).value_or(sbi::hart_state::started) == sbi::hart_state::stopped;
}
inline void power_off() noexcept { (void)firmware.system_reset(sbi::reset_type::shutdown); }

} // namespace board
