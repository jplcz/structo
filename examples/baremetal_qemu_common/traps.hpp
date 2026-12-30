// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file traps.hpp
 * @brief What the startup files call besides the test itself, for tests with one CPU and no interrupts: a trap ends the
 * test. Include it in one source file.
 */

#include "platform.hpp"

extern "C" {
void second_main() {} // This test has one CPU.
#if defined(__aarch64__) || defined(__arm__)
void gic_test_interrupt(int) { platform::exit(3); }
void test_non_secure_main() {}
int raise(int) { platform::exit(5); } // libgcc: a division by zero
#elif defined(__riscv)
void test_fault(unsigned long cause, unsigned long at) {
  rt::print("  fault ");
  rt::print_hex(cause);
  rt::print(" at ");
  rt::print_hex(at);
  rt::print("\n");
  platform::exit(4);
}
#else
void trap(unsigned long, void *) { platform::exit(4); }
#endif
}
