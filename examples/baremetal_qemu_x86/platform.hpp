// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file platform.hpp
 * @brief What the test kernels need of a PC on QEMU, i386 or x86-64: the serial port, exception vectors, the local
 * APIC with interrupts between CPUs and the start of the second one, a reset, and leaving QEMU.
 *
 * `exit` with anything but 0 needs `-device isa-debug-exit`.
 */

#include <reloco/array.hpp>

#include <cstddef>
#include <cstdint>

extern "C" {
extern const unsigned char vectors[];
extern const unsigned char second_start[];
extern const unsigned char second_start_end[];
}

namespace platform {

inline void out8(std::uint16_t port, std::uint8_t v) noexcept { asm volatile("outb %0, %1" ::"a"(v), "Nd"(port)); }
inline void out16(std::uint16_t port, std::uint16_t v) noexcept { asm volatile("outw %0, %1" ::"a"(v), "Nd"(port)); }
inline std::uint8_t in8(std::uint16_t port) noexcept {
  std::uint8_t v;
  asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
  return v;
}

inline constexpr std::uint16_t uart = 0x3F8;
inline bool uart_has_data() noexcept { return (in8(uart + 5) & 1) != 0; }
inline void uart_put(std::uint8_t c) noexcept {
  while ((in8(uart + 5) & 0x20) == 0) {
  }
  out8(uart, c);
}

inline void enable_interrupts() noexcept { asm volatile("sti" ::: "memory"); }
inline void disable_interrupts() noexcept { asm volatile("cli" ::: "memory"); }

inline volatile std::uint32_t &apic(std::uintptr_t offset) noexcept {
  return *reinterpret_cast<volatile std::uint32_t *>(0xFEE0'0000 + offset);
}
inline unsigned current_cpu() noexcept { return apic(0x20) >> 24; }
inline void end_of_interrupt() noexcept { apic(0xB0) = 0; }
/** @brief @p command is the lower half of the interrupt command register: a vector and how it is delivered. */
inline void send_ipi(unsigned cpu, std::uint32_t command) noexcept {
  while ((apic(0x300) & (1u << 12)) != 0) {
  }
  apic(0x310) = cpu << 24;
  apic(0x300) = command | (1u << 14);
}
inline void pause_a_little() noexcept {
  for (int i = 0; i < 1000; ++i)
    out8(0x80, 0); // about a microsecond each on a PC
}
/** @brief Starts @p cpu at `second_start`. */
inline void start_cpu(unsigned cpu) noexcept {
  volatile std::uint8_t *to;
  asm("" : "=r"(to) : "0"(0x8000)); // GCC takes such low addresses for null pointers
  for (std::size_t i = 0; second_start + i != second_start_end; ++i)
    to[i] = second_start[i];
  send_ipi(cpu, 5u << 8); // INIT
  for (int i = 0; i < 10; ++i)
    pause_a_little();
  send_ipi(cpu, (6u << 8) | 8); // startup, at page 8
  pause_a_little();
}

namespace detail {
struct gate {
  std::uint16_t offset_low;
  std::uint16_t selector;
  std::uint16_t type;
  std::uint16_t offset_middle;
#if defined(__x86_64__)
  std::uint32_t offset_high;
  std::uint32_t reserved;
#endif
};
inline reloco::array<gate, 256> gates{};
struct [[gnu::packed]] table_pointer {
  std::uint16_t limit;
  std::uintptr_t base;
};
} // namespace detail

/** @brief Exceptions, and the local APIC of this CPU; the old interrupt controllers are masked. Interrupts stay off. */
inline void begin_cpu() noexcept {
  std::uint16_t code;
  asm volatile("mov %%cs, %0" : "=r"(code));
  if (current_cpu() == 0) {
    for (std::size_t n = 0; n < detail::gates.size(); ++n) {
      const auto at = reinterpret_cast<std::uintptr_t>(&vectors[16 * n]);
      detail::gate &g = detail::gates[n];
      g.offset_low = static_cast<std::uint16_t>(at);
      g.selector = code;
      g.type = 0x8E00; // an interrupt gate
      g.offset_middle = static_cast<std::uint16_t>(at >> 16);
    }
    out8(0x21, 0xFF);
    out8(0xA1, 0xFF);
    out8(uart + 1, 0);
    out8(uart + 3, 3); // 8 bits
    out8(uart + 2, 1); // FIFOs
  }
  const detail::table_pointer idt{sizeof(detail::gates) - 1, reinterpret_cast<std::uintptr_t>(&detail::gates[0])};
  asm volatile("lidt %0" ::"m"(idt));
  apic(0xF0) = 0x1FF; // on, with vector 255 for spurious interrupts
}

/** @brief Restarts the machine; its memory stays as it is. */
[[noreturn]] inline void reset() noexcept {
  out8(0xCF9, 2);
  out8(0xCF9, 6);
  for (;;)
    asm volatile("hlt");
}
[[noreturn]] inline void exit(int code) noexcept {
  if (code == 0)
    out16(0x604, 0x2000); // ACPI: power off
  else
    out16(0x501, static_cast<std::uint16_t>(code)); // QEMU's exit status is 2 * code + 1
  for (;;)
    asm volatile("cli; hlt");
}

} // namespace platform
