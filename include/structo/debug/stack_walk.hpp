// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file stack_walk.hpp
 * @brief `structo::debug::walk_stack`: the calls that led to where an interrupted program was, by its frame pointers.
 * The profiler (`profiler.hpp`) and crash dumps (`crash_dump.hpp`) use it.
 *
 * @code
 * structo::debug::walk_stack<structo::debug::gdb_arm64>(frame, read_that_survives_faults,
 *                                                       [](std::uint64_t pc) noexcept { print(pc); });
 * @endcode
 *
 * Code compiled without `-fno-omit-frame-pointer` is not found. For Thumb code only Clang's frame pointers can be
 * followed. On Arm and RISC-V the second address may be a place in the first function again: what its last call
 * returned to.
 */

#include "gdb_arch.hpp"

#include <reloco/array.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace structo::debug {

/** @brief Whose registers these are, in crash dumps for one. */
enum class crash_arch : std::uint32_t { arm64 = 1, riscv64 = 2, riscv32 = 3, x86_64 = 4, i386 = 5, arm = 6 };

namespace detail {

template <typename Arch> struct crash_arch_of;
template <> struct crash_arch_of<gdb_arm64> : std::integral_constant<crash_arch, crash_arch::arm64> {};
template <> struct crash_arch_of<gdb_riscv<std::uint64_t>> : std::integral_constant<crash_arch, crash_arch::riscv64> {};
template <> struct crash_arch_of<gdb_riscv<std::uint32_t>> : std::integral_constant<crash_arch, crash_arch::riscv32> {};
template <> struct crash_arch_of<gdb_x86_64> : std::integral_constant<crash_arch, crash_arch::x86_64> {};
template <> struct crash_arch_of<gdb_arm> : std::integral_constant<crash_arch, crash_arch::arm> {};
template <> struct crash_arch_of<gdb_i386> : std::integral_constant<crash_arch, crash_arch::i386> {};

/** Registers that a report and a backtrace need by their meaning. */
struct crash_layout {
  unsigned pc;
  unsigned sp;
  unsigned frame_pointer;
  int link;            ///< The register with the return address, or -1.
  std::size_t word;    ///< Bytes of a word on the stack.
  int previous_offset; ///< Where the caller's frame pointer is, from the frame pointer,
  int return_offset;   ///< and the return address.
};
[[nodiscard]] constexpr crash_layout crash_layout_of(crash_arch arch) noexcept {
  switch (arch) {
  case crash_arch::arm64:
    return {32, 31, 29, 30, 8, 0, 8};
  case crash_arch::riscv64:
    return {32, 2, 8, 1, 8, -16, -8};
  case crash_arch::riscv32:
    return {32, 2, 8, 1, 4, -8, -4};
  case crash_arch::x86_64:
    return {16, 7, 6, -1, 8, 0, 8};
  case crash_arch::arm:
    return {15, 13, 11, 14, 4, 0, 4};
  case crash_arch::i386:
    break;
  }
  return {8, 4, 5, -1, 4, 0, 4};
}

/** What the function with a frame pointer has saved of its caller. */
struct return_to {
  std::uint64_t frame = 0;
  std::uint64_t address = 0;
};
template <typename Read>
[[nodiscard]] bool read_stack_word(Read &read, std::uint64_t at, std::size_t size, std::uint64_t &v) noexcept {
  reloco::array<std::uint8_t, 8> b{};
  if (!read(at, b.as_span().first(size)))
    return false;
  v = 0;
  for (std::size_t i = size; i-- != 0;)
    v = (v << 8) | b[i];
  return true;
}
template <typename Read>
[[nodiscard]] reloco::optional<return_to> caller_of(crash_arch arch, const crash_layout &l, std::uint64_t frame,
                                                    Read &read) noexcept {
  return_to to;
  if (!read_stack_word(read, frame + static_cast<std::uint64_t>(std::int64_t{l.previous_offset}), l.word, to.frame))
    return reloco::nullopt;
  if (arch == crash_arch::arm && to.frame != 0 && (to.frame <= frame || to.frame - frame > 0x10'0000)) {
    // No frame there: GCC's frame pointer is one word higher in A32 code, on the return address.
    to.address = to.frame;
    if (!read_stack_word(read, frame - 4, l.word, to.frame))
      return reloco::nullopt;
    return to;
  }
  if (!read_stack_word(read, frame + static_cast<std::uint64_t>(std::int64_t{l.return_offset}), l.word, to.address))
    return reloco::nullopt;
  return to;
}

/** Calls @p f with the address of each call, the innermost first: at most @p limit callers. @p get gives registers. */
template <typename Get, typename Read, typename F>
void walk_frames(crash_arch arch, Get &&get, Read &&read, F &&f, unsigned limit) noexcept {
  crash_layout l = crash_layout_of(arch);
  if (arch == crash_arch::arm && (get(16) & gdb_arm::thumb) != 0)
    l.frame_pointer = 7;
  const auto call = [arch](std::uint64_t to) noexcept { // within the call, not behind it
    return (arch == crash_arch::arm ? to & ~std::uint64_t{1} : to) - 1;
  };
  const std::uint64_t pc = get(l.pc);
  f(pc);
  std::uint64_t frame = get(l.frame_pointer);
  // In a function that has not made a call yet, the return address is still only in its register.
  const std::uint64_t link = l.link < 0 ? 0 : get(static_cast<unsigned>(l.link));
  auto up = caller_of(arch, l, frame, read);
  if (up && arch == crash_arch::arm && up->address != link && up->address - frame < 0x1'0000) {
    // The stack is no code: GCC's functions that call nobody save the frame pointer alone.
    f(call(link));
    frame = up->frame;
    up = caller_of(arch, l, frame, read);
  } else if (link != 0 && (!up || (up->address != link && link != pc)))
    f(call(link));
  for (unsigned n = 0; n < limit && up && up->address != 0; ++n) {
    f(call(up->address));
    if (up->frame <= frame)
      return; // stacks grow down: a caller's frame is above
    frame = up->frame;
    up = caller_of(arch, l, frame, read);
  }
}

} // namespace detail

/**
 * @brief Calls @p f with the address of each call that led to where @p frame was, the innermost first.
 *
 * @tparam Arch `gdb_arm64`, `gdb_riscv<Word>`, `gdb_x86_64`, `gdb_arm`, `gdb_i386`.
 * @param read `bool(std::uint64_t address, reloco::span<std::uint8_t> out)`: reads the stack. It returns false for what
 * is not there; the frame pointer of an interrupted program may be anything.
 * @param limit The most callers.
 */
template <typename Arch, typename Read, typename F>
void walk_stack(const typename Arch::frame_type &frame, Read &&read, F &&f, unsigned limit = 32) noexcept {
  detail::walk_frames(
      detail::crash_arch_of<Arch>::value, [&frame](unsigned n) noexcept { return Arch::get(frame, n); }, read, f,
      limit);
}

} // namespace structo::debug
