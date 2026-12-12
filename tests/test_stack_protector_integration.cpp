// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Compiled with -fstack-protector-all (and -mstack-protector-guard=global where needed): a real stack smash must
// reach Traits::stack_smashed through structo's __stack_chk_fail, using the guard set by set_stack_guard.

#include <gtest/gtest.h>
#include <reloco/lifetime.hpp>
#include <structo/runtime/stack_protector.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct test_traits {
  [[noreturn]] static void stack_smashed(std::uintptr_t return_address) noexcept {
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    std::fprintf(stderr, "structo: stack smashing detected near %#llx\n",
                 static_cast<unsigned long long>(return_address));
    RELOCO_END_UNSAFE_BUFFER_USAGE
    std::abort();
  }
};

volatile std::size_t overflow_by = 64;

// Writes past a local buffer. The canary sits between it and the return address, so the epilogue check fails.
RELOCO_BEGIN_UNSAFE_CODE
__attribute__((noinline)) void smash() {
  char buffer[16];
  // A plain store loop, not memset: a fortified memset (_FORTIFY_SOURCE) would catch the overflow itself.
  char *volatile out = buffer;
  RELOCO_BEGIN_UNSAFE_BUFFER_USAGE;
  for (std::size_t i = 0; i < sizeof(buffer) + overflow_by; ++i) {
    out[i] = 'A';
  }
  RELOCO_END_UNSAFE_BUFFER_USAGE;
  asm volatile("" : : "r"(buffer) : "memory");
}

__attribute__((noinline)) int well_behaved(int v) {
  char buffer[16];
  RELOCO_BEGIN_UNSAFE_BUFFER_USAGE;
  std::memset(buffer, v, sizeof(buffer));
  RELOCO_END_UNSAFE_BUFFER_USAGE;
  asm volatile("" : : "r"(buffer) : "memory");
  return buffer[3];
}
RELOCO_END_UNSAFE_CODE

class StackProtectorIntegrationTest : public ::testing::Test {};

TEST_F(StackProtectorIntegrationTest, GuardHasInitialValue) {
  EXPECT_EQ(__stack_chk_guard, static_cast<std::uintptr_t>(STRUCTO_STACK_GUARD_INITIAL));
}

TEST_F(StackProtectorIntegrationTest, IntactFramesReturnNormally) { EXPECT_EQ(well_behaved(7), 7); }

// EXPECT_DEATH expands to gtest-internal fprintf/pointer code.
RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
TEST_F(StackProtectorIntegrationTest, SmashedFrameCallsTraits) {
  EXPECT_DEATH(smash(), "structo: stack smashing detected near 0x");
}
RELOCO_END_UNSAFE_BUFFER_USAGE

// EXPECT_DEATH expands to gtest-internal fprintf/pointer code.
RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
TEST_F(StackProtectorIntegrationTest, SmashIsDetectedWithARandomizedGuard) {
  // Inside the death-test child: its frames hold the old guard, but nothing on the way back returns into them.
  EXPECT_DEATH(
      {
        structo::rt::set_stack_guard(structo::rt::stack_guard_from_entropy(0x1234));
        smash();
      },
      "stack smashing detected");
}
RELOCO_END_UNSAFE_BUFFER_USAGE

} // namespace

STRUCTO_STACK_PROTECTOR_RUNTIME(test_traits)
