// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file unit_tests.hpp
 * @brief Makes a kernel of `add_qemu_test_kernel` a program of unit tests (reloco's docs/testing.md). Include it in one
 * source file of the kernel; the others have the tests and include only `<reloco/test.hpp>` and the like.
 *
 * It has the kernel's entry, a heap in the kernel's own memory, and the serial port for what the tests print. QEMU ends
 * with status 0 if all tests pass. If an assertion fails, or an instruction is not allowed, the kernel first says in
 * which test.
 *
 * - `UNIT_TESTS_ONLY`: a text with patterns, as `--only` takes them: `"bitmap.*,buddy.*"`.
 * - `UNIT_TESTS_SEED`: another number gives the random tests other inputs.
 */

#include "platform.hpp"
#include "traps.hpp"

#include <reloco/array.hpp>
#include <reloco/string_view.hpp>
#include <reloco/test_runner.hpp>
#include <reloco/tlsf_allocator.hpp>

#include <cstddef>

#if !defined(UNIT_TESTS_ONLY)
#define UNIT_TESTS_ONLY ""
#endif
#if !defined(UNIT_TESTS_SEED)
#define UNIT_TESTS_SEED 0
#endif

namespace unit_tests {

/** @brief The heap of the tests. Each of them gives back all that it takes. */
alignas(std::max_align_t) inline reloco::array<std::byte, 512 * 1024> memory{};

/** @brief Writes to the serial port, whose function wants texts with a zero at the end. */
inline void print(reloco::string_view text) noexcept {
  while (!text.empty()) {
    reloco::array<char, 65> piece{};
    const std::size_t size = text.size() < piece.size() - 1 ? text.size() : piece.size() - 1;
    for (std::size_t i = 0; i < size; ++i)
      piece[i] = text[i];
    RELOCO_UNSAFE("the last character of the piece is always a zero") { rt::print(piece.data()); }
    text = text.substr(size);
  }
}

/** @brief Runs the tests and leaves QEMU. */
[[noreturn]] inline void run() noexcept {
#if defined(__i386__) || defined(__x86_64__)
  platform::begin_cpu(); // the vectors of exceptions
#endif
  reloco::tlsf_allocator heap{reloco::tlsf_allocator_context()};
  RELOCO_UNSAFE("only this CPU runs, and nothing else uses the memory") {
    if (!heap.context()->add_pool({(&memory)->data(), sizeof(memory)}))
      baremetal_panic("add_pool", __FILE__, __LINE__, "the heap is too small");
    const auto put = [](reloco::string_view text) noexcept { print(text); };
    reloco::test::run_options options(put, heap.ref());
    options.only = UNIT_TESTS_ONLY;
    options.seed = UNIT_TESTS_SEED;
    platform::exit(reloco::test::run(options).exit_code());
  }
}

} // namespace unit_tests

/** Says which test it was that ends the kernel. */
extern "C" RELOCO_UNSAFE_ATTR(
    "runtime.hpp declares it, and the definition there gives way to this one") void before_panic() noexcept {
  RELOCO_UNSAFE("only one CPU runs") {
    static bool is_first = true; // not again if this fails itself
    if (!is_first)
      return;
    is_first = false;
  }
  const auto put = [](reloco::string_view text) noexcept { unit_tests::print(text); };
  (void)reloco::test::write_running_test(reloco::test::output(put));
}

#if defined(__i386__) || defined(__x86_64__)
extern "C" RELOCO_UNSAFE_ATTR("the startup file calls it, and nothing else has this name") void kernel_main() {
  unit_tests::run();
}
#elif defined(__riscv)
extern "C" RELOCO_UNSAFE_ATTR("the startup file calls it, and nothing else has this name") void test_main(
    unsigned long) {
  unit_tests::run();
}
#else
extern "C" RELOCO_UNSAFE_ATTR("the startup file calls it, and nothing else has this name") void test_main() {
  unit_tests::run();
}
#endif
