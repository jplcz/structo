// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file runtime.hpp
 * @brief The little the freestanding test kernel needs: text out of QEMU virt's PL011 (polled, no setup needed
 * under QEMU), and the panic hook reloco's assertions call (`RELOCO_KERNEL_PANIC`, force-included into every
 * translation unit by `CMakeLists.txt`).
 */

extern "C" [[noreturn]] void baremetal_panic(const char *expression, const char *file, int line,
                                             const char *message) noexcept;

/** @brief Called first when the kernel ends with a panic or an exception. Does nothing unless the kernel defines one
 * that says more, such as which test it was (unit_tests.hpp). */
extern "C" void before_panic() noexcept;

#define RELOCO_KERNEL_PANIC(expr, file, line, msg) ::baremetal_panic((expr), (file), (line), (msg))

#ifdef __cplusplus
namespace rt {
void print(const char *text) noexcept;
void print_hex(unsigned long long value) noexcept;
} // namespace rt
#endif
