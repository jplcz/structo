// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file runtime.hpp
 * @brief Text, a clock and the end of the test through semihosting, which every Arm and RISC-V board of QEMU has, so
 * that none needs a driver for its UART or its timer. The PC has its own runtime (`baremetal_qemu_x86`).
 */

extern "C" [[noreturn]] void baremetal_panic(const char *expression, const char *file, int line,
                                             const char *message) noexcept;

#define RELOCO_KERNEL_PANIC(expr, file, line, msg) ::baremetal_panic((expr), (file), (line), (msg))

namespace rt {
void print(const char *text) noexcept;
void print_hex(unsigned long long value) noexcept;
} // namespace rt

namespace platform {
/** @brief Milliseconds, in steps of 10. */
unsigned long now_ms() noexcept;
[[noreturn]] void exit(int code) noexcept;
} // namespace platform
