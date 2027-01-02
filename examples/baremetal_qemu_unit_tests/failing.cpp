// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file failing.cpp
 * @brief Kernels that fail on purpose, each in another way: `FAILS` is 1, 2 or 3. run.sh looks that this is noticed,
 * and that the kernel says which test it was.
 */

#include "unit_tests.hpp"

#include <reloco/detail/assert.hpp>
#include <reloco/test.hpp>
#include <reloco/test_random.hpp>

namespace {

RELOCO_TEST(failing, passes_first) { RELOCO_CHECK_EQ(1, 1); }

#if FAILS == 1
RELOCO_TEST(failing, a_check) { RELOCO_CHECK_EQ(1 + 1, 3); }
#elif FAILS == 2
RELOCO_TEST_RANDOM(failing, an_assertion, 5) { RELOCO_ASSERT(any.up_to(5) > 5, "it is never so large"); }
#else
RELOCO_TEST(failing, an_instruction) {
  RELOCO_UNSAFE("the CPU refuses it, and the kernel ends") {
#if defined(__aarch64__) || defined(__arm__)
    asm volatile("udf #0");
#elif defined(__riscv)
    asm volatile("unimp");
#else
    asm volatile("ud2");
#endif
  }
}
#endif

} // namespace
