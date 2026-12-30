// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Compiled with -fstack-protector-all (and -mstack-protector-guard=global where needed): a real stack smash must
// reach Traits::stack_smashed through structo's __stack_chk_fail, using the guard set by set_stack_guard.

#include <gtest/gtest.h>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <structo/runtime/stack_protector.hpp>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct test_traits {
  [[noreturn]] static void stack_smashed(std::uintptr_t return_address) noexcept {
    RELOCO_UNSAFE("a literal format with its one argument") {
      std::fprintf(stderr, "structo: stack smashing detected near %#llx\n",
                   static_cast<unsigned long long>(return_address));
    }
    std::abort();
  }
};

std::atomic<std::size_t> overflow_by{64};

// Writes past a local buffer. The canary sits between it and the return address, so the epilogue check fails.
__attribute__((noinline)) void smash() {
  RELOCO_UNSAFE("the overflow is the point: the process ends in the epilogue check") {
    char buffer[16];
    // A plain store loop, not memset: a fortified memset (_FORTIFY_SOURCE) would catch the overflow itself.
    char *volatile out = buffer;
    for (std::size_t i = 0; i < reloco::saturating_sum(sizeof(buffer), overflow_by.load()); ++i) {
      out[i] = 'A';
    }
    asm volatile("" : : "r"(buffer) : "memory");
  }
}

__attribute__((noinline)) int well_behaved(int v) {
  RELOCO_UNSAFE("the buffer is filled to its own size, and only read by the assembly") {
    char buffer[16];
    std::memset(buffer, v, sizeof(buffer));
    asm volatile("" : : "r"(buffer) : "memory");
    return buffer[3];
  }
}

class StackProtectorIntegrationTest : public ::testing::Test {};

TEST_F(StackProtectorIntegrationTest, GuardHasInitialValue) {
  RELOCO_UNSAFE("only this thread runs, and it does not change the guard") {
    const std::uintptr_t guard = __stack_chk_guard;
    EXPECT_EQ(guard, static_cast<std::uintptr_t>(STRUCTO_STACK_GUARD_INITIAL));
  }
}

TEST_F(StackProtectorIntegrationTest, IntactFramesReturnNormally) { EXPECT_EQ(well_behaved(7), 7); }

// EXPECT_DEATH expands to gtest-internal fprintf/pointer code.
TEST_F(StackProtectorIntegrationTest, SmashedFrameCallsTraits) {
  EXPECT_DEATH(smash(), "structo: stack smashing detected near 0x");
}

// EXPECT_DEATH expands to gtest-internal fprintf/pointer code.
TEST_F(StackProtectorIntegrationTest, SmashIsDetectedWithARandomizedGuard) {
  // Inside the death-test child: its frames hold the old guard, but nothing on the way back returns into them.
  EXPECT_DEATH(
      {
        RELOCO_UNSAFE("no frame holding the old guard returns: the child ends in smash()") {
          structo::rt::set_stack_guard(structo::rt::stack_guard_from_entropy(0x1234));
        }
        smash();
      },
      "stack smashing detected");
}

} // namespace

STRUCTO_STACK_PROTECTOR_RUNTIME(test_traits)
