// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file test_cpu.cpp
 * @brief Tests of what depends on the CPU and cannot run in a program: interrupts are really masked and come back, and
 * memory is read at any address though the CPU may refuse that.
 */

#include <reloco/array.hpp>
#include <reloco/bit_ops.hpp>
#include <reloco/span.hpp>
#include <reloco/test.hpp>
#include <reloco/test_random.hpp>

#include <structo/sync/irq_guard.hpp>
#include <structo/sync/irq_spin_lock.hpp>
#include <structo/sync/kernel_spin_lock.hpp>
#include <structo/virtio/le_bytes.hpp>

#if defined(__aarch64__)
#include <structo/arch/arm64/irq_guard.hpp>
#elif defined(__arm__)
#include <structo/arch/arm/irq_guard.hpp>
#elif defined(__riscv)
#include <structo/arch/riscv/irq_guard.hpp>
#else
#include <structo/arch/x86/irq_guard.hpp>
#endif

#include <cstddef>
#include <cstdint>

namespace {

#if defined(__aarch64__)
using irq_traits = structo::arch::arm64::irq_traits;

/** Whether the CPU takes interrupts. */
bool takes_interrupts() noexcept {
  std::uint64_t daif = 0;
  RELOCO_UNSAFE("only reads the state of the CPU") { asm volatile("mrs %0, daif" : "=r"(daif)); }
  return (daif & 0x80) == 0;
}
/** Lets the CPU take interrupts. No device of the board is set up to send one. */
void allow_interrupts() noexcept {
  RELOCO_UNSAFE("no interrupt can come") { asm volatile("msr daifclr, #2" ::: "memory"); }
}
void forbid_interrupts() noexcept {
  RELOCO_UNSAFE("masks interrupts") { asm volatile("msr daifset, #2" ::: "memory"); }
}
#elif defined(__arm__)
using irq_traits = structo::arch::arm::irq_traits;

bool takes_interrupts() noexcept {
  std::uint32_t cpsr = 0;
  RELOCO_UNSAFE("only reads the state of the CPU") { asm volatile("mrs %0, cpsr" : "=r"(cpsr)); }
  return (cpsr & 0x80) == 0;
}
void allow_interrupts() noexcept {
  RELOCO_UNSAFE("no interrupt can come") { asm volatile("cpsie i" ::: "memory"); }
}
void forbid_interrupts() noexcept {
  RELOCO_UNSAFE("masks interrupts") { asm volatile("cpsid i" ::: "memory"); }
}
#elif defined(__riscv)
using irq_traits = structo::arch::riscv::irq_traits;

bool takes_interrupts() noexcept {
  unsigned long sstatus = 0;
  RELOCO_UNSAFE("only reads the state of the CPU") { asm volatile("csrr %0, sstatus" : "=r"(sstatus)); }
  return (sstatus & 2) != 0;
}
void allow_interrupts() noexcept {
  RELOCO_UNSAFE("no interrupt can come") { asm volatile("csrsi sstatus, 2" ::: "memory"); }
}
void forbid_interrupts() noexcept {
  RELOCO_UNSAFE("masks interrupts") { asm volatile("csrci sstatus, 2" ::: "memory"); }
}
#else
using irq_traits = structo::arch::x86::irq_traits;

bool takes_interrupts() noexcept {
  unsigned long flags = 0;
  RELOCO_UNSAFE("only reads the state of the CPU") { asm volatile("pushf; pop %0" : "=r"(flags)); }
  return (flags & 0x200) != 0;
}
void allow_interrupts() noexcept {
  RELOCO_UNSAFE("no interrupt can come") { asm volatile("sti" ::: "memory"); }
}
void forbid_interrupts() noexcept {
  RELOCO_UNSAFE("masks interrupts") { asm volatile("cli" ::: "memory"); }
}
#endif

using guard = structo::sync::irq_guard<irq_traits>;

/** Interrupts are allowed in the test, and forbidden again behind it. */
struct with_interrupts {
  with_interrupts() noexcept { allow_interrupts(); }
  ~with_interrupts() { forbid_interrupts(); }
  with_interrupts(const with_interrupts &) = delete;
  with_interrupts &operator=(const with_interrupts &) = delete;
};

RELOCO_TEST_WITH(with_interrupts, irq_guard, masks_and_restores) {
  RELOCO_REQUIRE(takes_interrupts());
  {
    const guard outer;
    RELOCO_CHECK(!takes_interrupts());
    {
      const guard inner;
      RELOCO_CHECK(!takes_interrupts());
    }
    RELOCO_CHECK(!takes_interrupts(), "the inner guard must not allow what the outer one forbids");
  }
  RELOCO_CHECK(takes_interrupts());
}

RELOCO_TEST_WITH(with_interrupts, irq_guard, unlocks_early_and_once) {
  guard g;
  g.unlock();
  RELOCO_CHECK(takes_interrupts());
  forbid_interrupts();
  g.unlock();
  RELOCO_CHECK(!takes_interrupts(), "the second unlock does nothing");
}

RELOCO_TEST(irq_guard, leaves_them_forbidden) {
  RELOCO_REQUIRE(!takes_interrupts());
  {
    const guard g;
    RELOCO_CHECK(!takes_interrupts());
  }
  RELOCO_CHECK(!takes_interrupts());
}

/** There is one CPU, which owns all locks that are held. */
struct lock_traits {
  using owner_type = std::uintptr_t;
  static owner_type current_owner() noexcept { return 1; }
};

RELOCO_TEST_WITH(with_interrupts, irq_spin_lock, masks_while_it_is_held) {
  const structo::sync::irq_spin_lock<structo::sync::kernel_spin_lock<lock_traits>, guard> lock;
  {
    const auto held = lock.lock();
    RELOCO_CHECK(!takes_interrupts());
  }
  RELOCO_CHECK(takes_interrupts());
}

/** The CPUs of some boards refuse addresses that are no multiple of the size. */
RELOCO_TEST_RANDOM(le_bytes, at_any_address, 300) {
  reloco::array<std::byte, 24> memory{};
  const std::size_t at = static_cast<std::size_t>(any.up_to(15));
  const auto value = any.any<std::uint64_t>();
  RELOCO_SHOW(at);
  RELOCO_SHOW(value);
  const reloco::span<std::byte> part = memory.as_span().subspan(at, 8);
  structo::virtio::store_le(part, value);
  RELOCO_CHECK_EQ(part[0], static_cast<std::byte>(value & 0xFF));
  RELOCO_CHECK_EQ(structo::virtio::load_le<std::uint64_t>(part), value);
  RELOCO_CHECK_EQ(structo::virtio::load_le<std::uint32_t>(part), static_cast<std::uint32_t>(value));
  RELOCO_CHECK_EQ(structo::virtio::load_le<std::uint16_t>(part.subspan(6)), static_cast<std::uint16_t>(value >> 48));
}

/** With the instructions of the CPU, or what stands in for them. */
RELOCO_TEST_RANDOM(bits, are_found_and_counted, 300) {
  const auto at = static_cast<unsigned int>(any.up_to(63));
  const auto other = static_cast<unsigned int>(any.up_to(63));
  RELOCO_SHOW(at);
  RELOCO_SHOW(other);
  const std::uint64_t value = (std::uint64_t{1} << at) | (std::uint64_t{1} << other);
  RELOCO_CHECK_EQ(reloco::trailing_zeros(value), at < other ? at : other);
  RELOCO_CHECK_EQ(reloco::leading_zeros(value), 63 - (at < other ? other : at));
  RELOCO_CHECK_EQ(reloco::count_ones(value), at == other ? 1u : 2u);
  const auto half = static_cast<std::uint32_t>(value >> 32);
  RELOCO_CHECK_EQ(reloco::count_ones(half), (at >= 32 ? 1u : 0u) + (other >= 32 && other != at ? 1u : 0u));
  RELOCO_CHECK_EQ(reloco::trailing_zeros(half | 0x8000'0000u) <= 31, true);
}

} // namespace
