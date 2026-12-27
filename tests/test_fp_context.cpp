// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include <structo/arch/arm/vfp_context.hpp>
#include <structo/arch/arm64/fpsimd_context.hpp>
#include <structo/arch/fp_context.hpp>
#include <structo/arch/lazy_context.hpp>
#include <structo/arch/pte_field.hpp>
#include <structo/arch/riscv/fpe_context.hpp>
#include <structo/hypervisor/vcpu_state_guard.hpp>

#include <gtest/gtest.h>

#include "test_global.hpp"

#include <reloco/array.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>

namespace {

namespace sa = structo::arch;

// ---------------------------------------------------------------------------
// Fakes: one control register, two status registers and a bank, all recording into one log.
// ---------------------------------------------------------------------------

const test_global<std::string> events;

struct fake_control {
  std::uint32_t raw{0};
  static inline const test_global<std::atomic<std::uint32_t>> hw;
  static fake_control read() noexcept {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return fake_control{hw.get()}; }
  }
  void write() const noexcept {
    RELOCO_UNSAFE("only this thread uses the mock registers") {
      hw.get() = raw;
      events.get() += "C";
    }
  }
};
using fake_enable_field = sa::pte_bit_field<4, 2, std::uint32_t>;
using fake_gate = sa::fp_field_gate<fake_control, fake_enable_field, 0b11U, 0b00U>;

template <char Name> struct fake_status {
  std::uint32_t raw{0};
  static inline const test_global<std::atomic<std::uint32_t>> hw;
  static fake_status read() noexcept {
    RELOCO_UNSAFE("only this thread uses the mock registers") {
      events.get() += static_cast<char>(Name - 'A' + 'a'); // lower case: read
      return fake_status{hw.get()};
    }
  }
  void write() const noexcept {
    RELOCO_UNSAFE("only this thread uses the mock registers") {
      hw.get() = raw;
      events.get() += Name; // upper case: written
    }
  }
};
using fake_status_set = sa::fp_sysreg_set<fake_status<'S'>, fake_status<'T'>>;

struct fake_lanes {
  reloco::array<std::uint64_t, 2> lanes{};
};

struct fake_bank {
  using state_type = fake_lanes;
  static inline const test_global<state_type> hw;
  static void save(state_type &s) noexcept {
    RELOCO_UNSAFE("only this thread uses the mock registers") {
      s = hw.get();
      events.get() += "b";
    }
  }
  static void restore(const state_type &s) noexcept {
    RELOCO_UNSAFE("only this thread uses the mock registers") {
      hw.get() = s;
      events.get() += "B";
    }
  }
};

using fake_regs = sa::fp_regs<fake_gate, fake_bank, fake_status_set>;

void reset_fakes() noexcept {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    events.get().clear();
    fake_control::hw.get() = 0;
    fake_status<'S'>::hw.get() = 0;
    fake_status<'T'>::hw.get() = 0;
    fake_bank::hw.get() = {};
  }
}

class FpContextTest : public ::testing::Test {
protected:
  void SetUp() override { reset_fakes(); }
};

} // namespace

// ---------------------------------------------------------------------------
// Gate block: the real registers' fields, decided on the host.
// ---------------------------------------------------------------------------

TEST(FpGate, Arm64FpenEnablesOnlyAtBothLevels) {
  using gate = structo::arch::arm64::fpsimd_gate;
  using reg = structo::arch::arm64::sysreg_raw::cpacr_el1;
  const reg on = gate::with_enabled(reg{0x1});
  EXPECT_EQ(on.raw, 0x1u | (0b11ull << 20)); // bits 20-21, the other bits kept
  EXPECT_TRUE(gate::enabled_in(on));
  EXPECT_FALSE(gate::enabled_in(reg{0b01ull << 20})); // EL0 still traps
  const reg off = gate::with_disabled(on);
  EXPECT_EQ(off.raw, 0x1u);
  EXPECT_FALSE(gate::enabled_in(off));
}

TEST(FpGate, RiscvFsRunsInEveryStateButOff) {
  using gate = structo::arch::riscv::fpe_gate;
  using reg = structo::arch::riscv::sysreg_raw::sstatus;
  EXPECT_EQ(gate::with_enabled(reg{0}).raw, 0b11ull << 13); // Dirty
  for (std::uint64_t fs = 1; fs <= 3; ++fs)
    EXPECT_TRUE(gate::enabled_in(reg{fs << 13})) << fs;
  EXPECT_FALSE(gate::enabled_in(reg{0}));
  EXPECT_EQ(gate::with_disabled(reg{(0b10ull << 13) | 0x2}).raw, 0x2u);
}

TEST(FpGate, ArmFpexcEnIsBit30) {
  using gate = structo::arch::arm::vfp_gate;
  using reg = structo::arch::arm::sysreg_raw::fpexc;
  EXPECT_EQ(gate::with_enabled(reg{0x7}).raw, 0x7u | (1u << 30));
  EXPECT_TRUE(gate::enabled_in(reg{1u << 30}));
  EXPECT_EQ(gate::with_disabled(reg{0xFFFF'FFFFu}).raw, 0xFFFF'FFFFu & ~(1u << 30));
}

TEST_F(FpContextTest, GateReadsModifiesAndWritesItsRegister) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    fake_control::hw.get() = 0x101;
    EXPECT_FALSE(fake_gate::is_enabled());
    fake_gate::enable();
    EXPECT_EQ(fake_control::hw.get(), 0x101u | (0b11u << 4));
    EXPECT_TRUE(fake_gate::is_enabled());
    fake_gate::disable();
    EXPECT_EQ(fake_control::hw.get(), 0x101u);
    EXPECT_EQ(events.get(), "CC");
  }
}

// ---------------------------------------------------------------------------
// Bank layouts: what the asm offsets assume, checked on every host.
// ---------------------------------------------------------------------------

TEST(FpBank, LayoutsMatchTheRegisterFiles) {
  EXPECT_EQ(sizeof(structo::arch::arm64::fpsimd_bank::state_type), 512u);
  EXPECT_EQ(alignof(structo::arch::arm64::fpsimd_bank::state_type), 16u);
  EXPECT_EQ(sizeof(structo::arch::arm::vfp_bank::state_type), 256u);
  EXPECT_EQ(sizeof(structo::arch::riscv::fpe_bank::state_type), 256u);
}

// ---------------------------------------------------------------------------
// Status block and composition.
// ---------------------------------------------------------------------------

TEST_F(FpContextTest, StatusSetSavesAndRestoresEachRegisterInOrder) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    fake_status<'S'>::hw.get() = 5;
    fake_status<'T'>::hw.get() = 7;
    fake_status_set::state_type st{};
    fake_status_set::save(st);
    EXPECT_EQ(std::get<0>(st).raw, 5u);
    EXPECT_EQ(std::get<1>(st).raw, 7u);
    fake_status<'S'>::hw.get() = fake_status<'T'>::hw.get() = 0;
    fake_status_set::restore(st);
    EXPECT_EQ(fake_status<'S'>::hw.get(), 5u);
    EXPECT_EQ(fake_status<'T'>::hw.get(), 7u);
    EXPECT_EQ(events.get(), "stST");
  }
}

TEST_F(FpContextTest, RegsMoveTheBankBeforeTheStatusRegisters) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    fake_bank::hw.get() = {{1, 2}};
    fake_status<'S'>::hw.get() = 3;
    fake_regs::state_type st{};
    fake_regs::save_context(st);
    EXPECT_EQ(events.get(), "bst");

    reset_fakes();
    fake_regs::restore_context(st);
    EXPECT_EQ(events.get(), "BST"); // the status registers are the last word
    EXPECT_EQ(fake_bank::hw.get().lanes[1], 2u);
    EXPECT_EQ(fake_status<'S'>::hw.get(), 3u);
  }
}

// ---------------------------------------------------------------------------
// Integration: the blocks plugged into lazy_context_switcher and vcpu_entry_guard.
// ---------------------------------------------------------------------------

namespace {

struct trap_frame {};

struct fake_fp_traits : fake_regs, structo::arch::static_per_cpu_storage<2, std::size_t> {};
using fake_switcher = structo::arch::lazy_context_switcher<fake_fp_traits>;

} // namespace

TEST_F(FpContextTest, LazySwitcherOpensTheGateAndLoadsTheContextOnFirstTrap) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    fake_switcher::context_type ctx;
    ctx.state().bank.lanes[0] = 42;

    auto r = fake_switcher::on_trap(ctx, trap_frame{}, std::size_t{0});

    ASSERT_TRUE(r);
    EXPECT_TRUE(*r);
    EXPECT_TRUE(fake_gate::is_enabled());
    EXPECT_EQ(fake_bank::hw.get().lanes[0], 42u);
    EXPECT_EQ(events.get().substr(0, 1), "C"); // the gate opens before any register moves
    fake_switcher::on_thread_leave(ctx, 0);
    EXPECT_FALSE(fake_gate::is_enabled());
  }
}

TEST_F(FpContextTest, LazySwitcherSavesWhatTheThreadLeftInTheRegisters) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    fake_switcher::context_type ctx;
    ASSERT_TRUE(fake_switcher::on_trap(ctx, trap_frame{}, std::size_t{0}));
    fake_bank::hw.get() = {{9, 8}};
    fake_status<'T'>::hw.get() = 6;

    fake_switcher::on_thread_leave(ctx, 0); // saves the resident registers, then closes the gate

    EXPECT_EQ(ctx.state().bank.lanes[0], 9u);
    EXPECT_EQ(std::get<1>(ctx.state().status).raw, 6u);
  }
}

TEST_F(FpContextTest, VcpuGuardSwitchesGuestAndHostThroughTheSameBlocks) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    using traits = structo::arch::fp_vcpu_traits<fake_regs>;
    fake_bank::hw.get() = {{1, 1}}; // host
    traits::state_type guest{};
    guest.bank.lanes[0] = 7;
    {
      structo::hypervisor::vcpu_entry_guard<traits> g(guest);
      EXPECT_EQ(fake_bank::hw.get().lanes[0], 7u); // guest loaded
      fake_bank::hw.get().lanes[0] = 8;            // guest runs
    }
    EXPECT_EQ(guest.bank.lanes[0], 8u);          // guest saved
    EXPECT_EQ(fake_bank::hw.get().lanes[0], 1u); // host back
  }
}
