// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file crash_dump.hpp
 * @brief Crash dumps: a kernel that is about to restart leaves its registers, stacks and last log messages in memory
 * that a reset does not clear, and finds them when it boots again. It can then print a report with a backtrace
 * (`print_crash_dump`), or store the bytes for `scripts/crash_dump.py`, which makes a core file for GDB of them.
 *
 * @code
 * // 64 KiB that neither the linker script nor the boot loader gives to anybody.
 * reloco::span<std::uint8_t> region = reserved_memory();
 *
 * void panic(const arm64_frame &frame, const char *why) {     // the other CPUs stopped, interrupts masked
 *   structo::debug::crash_writer dump(region);
 *   dump.reason(why);
 *   dump.cpu<structo::debug::gdb_arm64>(0, frame);
 *   dump.stack(frame.sp, 4096, read_that_survives_faults);    // `gdb_stub`'s target has such a function
 *   structo::debug::save_log(dump, log_sink, 16 * 1024);      // crash_log.hpp
 *   dump.finish();
 *   clean_data_cache(region);                                 // if a reset turns the caches off
 *   reset();
 * }
 *
 * void boot() {
 *   if (const auto dump = structo::debug::crash_dump::find(region)) {
 *     structo::debug::print_crash_dump(*dump, print, print_symbol);
 *     store(dump->bytes());
 *   }
 *   structo::debug::clear_crash_dump(region);
 * @endcode
 *
 * The region holds notes one after the other, each with a checksum. A crash while the dump is written, or memory that
 * loses a few bits, costs the notes from there on, not those before: `complete()` tells.
 */

#include "gdb_arch.hpp"

#include <reloco/array.hpp>
#include <reloco/crc.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace structo::debug {

/** @brief The kinds of notes. Readers skip those they do not know. */
enum class crash_note : std::uint32_t {
  none = 0,
  reason = 1, ///< Text.
  cpu = 2,    ///< CPU number and `crash_arch`, 4 bytes each; then its registers, 8 bytes each, as GDB numbers them.
  memory = 3, ///< Address, 8 bytes; then what is there.
  log = 4,    ///< Text.
  build = 5,  ///< What identifies the build: its ELF build ID, say.
  done = 6,   ///< Empty: the dump is complete.
};

/** @brief Whose registers a `crash_note::cpu` has. */
enum class crash_arch : std::uint32_t { arm64 = 1, riscv64 = 2, riscv32 = 3, x86_64 = 4, i386 = 5, arm = 6 };

namespace detail {

template <typename Arch> struct crash_arch_of;
template <> struct crash_arch_of<gdb_arm64> : std::integral_constant<crash_arch, crash_arch::arm64> {};
template <> struct crash_arch_of<gdb_riscv<std::uint64_t>> : std::integral_constant<crash_arch, crash_arch::riscv64> {};
template <> struct crash_arch_of<gdb_riscv<std::uint32_t>> : std::integral_constant<crash_arch, crash_arch::riscv32> {};
template <> struct crash_arch_of<gdb_x86_64> : std::integral_constant<crash_arch, crash_arch::x86_64> {};
template <> struct crash_arch_of<gdb_arm> : std::integral_constant<crash_arch, crash_arch::arm> {};
template <> struct crash_arch_of<gdb_i386> : std::integral_constant<crash_arch, crash_arch::i386> {};

inline constexpr reloco::string_view crash_magic = "SCRASH01"; ///< Then the notes.
inline constexpr std::size_t crash_note_header = 12;           ///< Kind, length, CRC-32 of both and the data.

[[nodiscard]] constexpr std::size_t crash_padded(std::size_t n) noexcept { return (n + 3) & ~std::size_t{3}; }

constexpr void crash_put(reloco::span<std::uint8_t> out, std::uint64_t v) noexcept {
  for (std::uint8_t &b : out) {
    b = static_cast<std::uint8_t>(v);
    v >>= 8;
  }
}
[[nodiscard]] constexpr std::uint64_t crash_get(reloco::span<const std::uint8_t> in) noexcept {
  std::uint64_t v = 0;
  for (std::size_t i = in.size(); i-- != 0;)
    v = (v << 8) | in[i];
  return v;
}
[[nodiscard]] constexpr std::uint32_t crash_crc(reloco::span<const std::uint8_t> kind_and_length,
                                                reloco::span<const std::uint8_t> data) noexcept {
  reloco::crc32 crc;
  crc.update(kind_and_length);
  crc.update(data);
  return crc.value();
}

[[nodiscard]] constexpr unsigned crash_registers(crash_arch arch) noexcept {
  switch (arch) {
  case crash_arch::arm64:
    return gdb_arm64::registers;
  case crash_arch::riscv64:
  case crash_arch::riscv32:
    return gdb_riscv<std::uint64_t>::registers;
  case crash_arch::x86_64:
    return gdb_x86_64::registers;
  case crash_arch::i386:
    return gdb_i386::registers;
  case crash_arch::arm:
    return gdb_arm::registers;
  }
  return 0;
}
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

inline constexpr reloco::array<reloco::string_view, 34> crash_arm64_names{
    "x0",  "x1",  "x2",  "x3",  "x4",  "x5",  "x6",  "x7",  "x8",  "x9",    "x10", "x11",
    "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x19", "x20", "x21",   "x22", "x23",
    "x24", "x25", "x26", "x27", "x28", "x29", "x30", "sp",  "pc",  "pstate"};
inline constexpr reloco::array<reloco::string_view, 33> crash_riscv_names{
    "zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2", "s0", "s1",  "a0",  "a1", "a2", "a3", "a4", "a5", "a6",
    "a7",   "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6", "pc"};
inline constexpr reloco::array<reloco::string_view, 24> crash_x86_64_names{
    "rax", "rbx", "rcx", "rdx", "rsi", "rdi",    "rbp", "rsp", "r8", "r9", "r10", "r11",
    "r12", "r13", "r14", "r15", "rip", "eflags", "cs",  "ss",  "ds", "es", "fs",  "gs"};
inline constexpr reloco::array<reloco::string_view, 16> crash_i386_names{
    "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi", "eip", "eflags", "cs", "ss", "ds", "es", "fs", "gs"};
inline constexpr reloco::array<reloco::string_view, 17> crash_arm_names{
    "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc", "cpsr"};

} // namespace detail

/** @brief The name of register @p n; empty if there is none. */
[[nodiscard]] constexpr reloco::string_view crash_register_name(crash_arch arch, unsigned n) noexcept {
  if (n >= detail::crash_registers(arch))
    return {};
  switch (arch) {
  case crash_arch::arm64:
    return detail::crash_arm64_names[n];
  case crash_arch::riscv64:
  case crash_arch::riscv32:
    return detail::crash_riscv_names[n];
  case crash_arch::x86_64:
    return detail::crash_x86_64_names[n];
  case crash_arch::i386:
    return detail::crash_i386_names[n];
  case crash_arch::arm:
    return detail::crash_arm_names[n];
  }
  return {};
}

/** @brief Makes @p region hold no dump. */
inline void clear_crash_dump(reloco::span<std::uint8_t> region) noexcept {
  for (std::uint8_t &b : region.first(region.size() < detail::crash_magic.size() ? region.size() : 8))
    b = 0;
}

/**
 * @brief Writes a dump into a region of memory. Whatever does not fit is left out, whole notes or the end of memory and
 * text: write what matters most first. Each function returns false if something was left out.
 */
class RELOCO_POINTER crash_writer {
public:
  /** @brief Begins a dump, over the one that may be there. */
  explicit crash_writer(reloco::span<std::uint8_t> region RELOCO_LIFETIMEBOUND) noexcept : region_(region) {
    if (region_.size() < detail::crash_magic.size() + detail::crash_note_header)
      return;
    clear_crash_dump(region_);
    used_ = detail::crash_magic.size();
    end_here();
    for (std::size_t i = 0; i < detail::crash_magic.size(); ++i)
      region_[i] = static_cast<std::uint8_t>(detail::crash_magic[i]);
  }

  bool reason(reloco::string_view text) noexcept { return bytes(crash_note::reason, text); }
  bool build(reloco::span<const std::uint8_t> id) noexcept { return bytes(crash_note::build, id); }

  /** @brief The registers of a CPU. The first is the one that crashed. @p Arch as for `gdb_stub`. */
  template <typename Arch> bool cpu(unsigned number, const typename Arch::frame_type &frame) noexcept {
    const std::size_t size = 8 + 8 * std::size_t{Arch::registers};
    const auto out = begin(size);
    if (out.size() < size)
      return false;
    detail::crash_put(out.first(4), number);
    detail::crash_put(out.subspan(4, 4), static_cast<std::uint32_t>(detail::crash_arch_of<Arch>::value));
    for (unsigned n = 0; n < Arch::registers; ++n)
      detail::crash_put(out.subspan(8 + 8 * std::size_t{n}, 8), Arch::get(frame, n));
    commit(crash_note::cpu, size);
    return true;
  }

  /**
   * @brief @p size bytes of memory from @p address, read with `bool read(std::uint64_t address,
   * reloco::span<std::uint8_t> out)`, which must survive addresses that do not exist: the note ends before the first.
   */
  template <typename Read> bool memory(std::uint64_t address, std::size_t size, Read &&read) noexcept {
    const auto out = begin(size < region_.size() ? size + 8 : region_.size());
    if (out.size() <= 8)
      return size == 0;
    detail::crash_put(out.first(8), address);
    const auto data = out.subspan(8);
    std::size_t done = 0;
    for (std::size_t step = 256; done < data.size() && step != 0;) {
      const std::size_t n = data.size() - done < step ? data.size() - done : step;
      if (read(address + done, data.subspan(done, n)))
        done += n;
      else
        step = n / 2;
    }
    if (done != 0)
      commit(crash_note::memory, 8 + done);
    return done == size;
  }
  /**
   * @brief At least @p size bytes of the stack whose pointer is @p sp, read as for `memory`. They begin a little
   * before: functions that call nobody may use what is there, and GDB takes stacks from a core file only in whole
   * blocks of 64 bytes.
   */
  template <typename Read> bool stack(std::uint64_t sp, std::size_t size, Read &&read) noexcept {
    constexpr std::uint64_t block = 64;
    const std::uint64_t at = sp & ~(block - 1);
    const std::uint64_t end = (sp + size + block - 1) & ~(block - 1);
    reloco::array<std::uint8_t, 128> below{};
    const std::uint64_t from = at >= below.size() && read(at - below.size(), below.as_span()) ? at - below.size() : at;
    return memory(from, static_cast<std::size_t>(end - from), read);
  }
  /** @brief A copy of @p data, which is at @p address. */
  bool memory(std::uint64_t address, reloco::span<const std::uint8_t> data) noexcept {
    return memory(address, data.size(), [data, address](std::uint64_t at, reloco::span<std::uint8_t> out) noexcept {
      out.copy_from(data.subspan(static_cast<std::size_t>(at - address), out.size()));
      return true;
    });
  }

  /**
   * @brief The last @p limit bytes of the text that @p write produces: it is called once, with a `void(string_view)` to
   * call as often as it likes. For logs, whose end matters more than their beginning.
   */
  template <typename Write> bool log(std::size_t limit, Write &&write) noexcept {
    const auto out = begin(limit);
    std::size_t at = 0;
    std::uint64_t total = 0;
    write([out, &at, &total](reloco::string_view text) noexcept {
      for (const char c : text) {
        ++total;
        if (out.empty())
          continue;
        out[at] = static_cast<std::uint8_t>(c);
        at = at + 1 == out.size() ? 0 : at + 1;
      }
    });
    if (total == 0 || out.empty())
      return total == 0;
    if (total <= out.size()) {
      commit(crash_note::log, static_cast<std::size_t>(total));
      return true;
    }
    // The oldest byte is at `at`: turn the ring around in place.
    reverse(out.first(at));
    reverse(out.subspan(at));
    reverse(out);
    commit(crash_note::log, out.size());
    return false;
  }

  /** @brief The dump is complete. */
  bool finish() noexcept { return bytes(crash_note::done, reloco::string_view()); }
  /** @brief How much of the region is used. */
  [[nodiscard]] std::size_t size() const noexcept { return used_; }

private:
  /** Room for a note's data, up to @p size bytes, behind where its header goes. A header for the end always fits. */
  [[nodiscard]] reloco::span<std::uint8_t> begin(std::size_t size) const noexcept RELOCO_LIFETIMEBOUND {
    const std::size_t taken = used_ + 2 * detail::crash_note_header;
    if (used_ == 0 || taken >= region_.size())
      return {};
    const std::size_t room = (region_.size() - taken) & ~std::size_t{3};
    return region_.subspan(used_ + detail::crash_note_header, size < room ? size : room);
  }
  /** Makes what `begin` gave a note: first what comes behind it, then its header, the checksum last. */
  void commit(crash_note kind, std::size_t size) noexcept {
    const std::size_t at = used_;
    for (std::size_t i = size; i < detail::crash_padded(size); ++i)
      region_[at + detail::crash_note_header + i] = 0;
    used_ += detail::crash_note_header + detail::crash_padded(size);
    end_here();
    const auto header = region_.subspan(at, detail::crash_note_header);
    detail::crash_put(header.first(4), static_cast<std::uint32_t>(kind));
    detail::crash_put(header.subspan(4, 4), size);
    detail::crash_put(header.subspan(8, 4),
                      detail::crash_crc(header.first(8), region_.subspan(at + detail::crash_note_header, size)));
  }
  void end_here() noexcept {
    for (std::uint8_t &b : region_.subspan(used_, detail::crash_note_header))
      b = 0; // no note: its checksum would not be 0
  }
  template <typename Bytes> bool bytes(crash_note kind, const Bytes &data) noexcept {
    const auto out = begin(data.size());
    if (used_ == 0 || (out.empty() && !data.empty()))
      return false;
    if (data.empty() && used_ + 2 * detail::crash_note_header > region_.size())
      return false;
    for (std::size_t i = 0; i < out.size(); ++i)
      out[i] = static_cast<std::uint8_t>(data[i]);
    commit(kind, out.size());
    return out.size() == data.size();
  }
  static void reverse(reloco::span<std::uint8_t> s) noexcept {
    for (std::size_t i = 0, j = s.size(); i + 1 < j; ++i) {
      --j;
      const std::uint8_t c = s[i];
      s[i] = s[j];
      s[j] = c;
    }
  }

  reloco::span<std::uint8_t> region_;
  std::size_t used_ = 0; ///< 0: the region is too small for anything.
};

/** @brief A dump that was found. Every address in it is one of the kernel that crashed. */
class RELOCO_POINTER crash_dump {
public:
  struct RELOCO_POINTER note {
    crash_note kind = crash_note::none;
    reloco::span<const std::uint8_t> data{};
  };
  /** @brief A CPU's registers. */
  struct RELOCO_POINTER cpu {
    unsigned number = 0;
    crash_arch arch{};
    reloco::span<const std::uint8_t> registers{};
    [[nodiscard]] unsigned count() const noexcept { return static_cast<unsigned>(registers.size() / 8); }
    [[nodiscard]] std::uint64_t get(unsigned n) const noexcept {
      return n < count() ? detail::crash_get(registers.subspan(8 * std::size_t{n}, 8)) : 0;
    }
    [[nodiscard]] std::uint64_t pc() const noexcept { return get(detail::crash_layout_of(arch).pc); }
    [[nodiscard]] std::uint64_t sp() const noexcept { return get(detail::crash_layout_of(arch).sp); }
  };

  /** @brief The dump in @p region, if there is one with at least one note. Also for bytes stored by an earlier boot. */
  [[nodiscard]] static reloco::optional<crash_dump>
  find(reloco::span<const std::uint8_t> region RELOCO_LIFETIMEBOUND) noexcept {
    if (region.size() < detail::crash_magic.size())
      return reloco::nullopt;
    for (std::size_t i = 0; i < detail::crash_magic.size(); ++i)
      if (region[i] != static_cast<std::uint8_t>(detail::crash_magic[i]))
        return reloco::nullopt;
    crash_dump d;
    std::size_t at = detail::crash_magic.size();
    while (const auto n = note_at(region, at)) {
      d.complete_ = n->kind == crash_note::done;
      at += detail::crash_note_header + detail::crash_padded(n->data.size());
      if (d.complete_)
        break;
    }
    if (at == detail::crash_magic.size())
      return reloco::nullopt;
    d.bytes_ = region.first(at < region.size() ? at : region.size());
    return d;
  }

  /** @brief All of it was written, and nothing damaged since. */
  [[nodiscard]] bool complete() const noexcept { return complete_; }
  /** @brief The part of the region that has the dump: to be stored or sent somewhere. */
  [[nodiscard]] reloco::span<const std::uint8_t> bytes() const noexcept { return bytes_; }

  /** @brief Calls @p f with every `note`, in the order in which they were written. */
  template <typename F> void each(F &&f) const noexcept {
    std::size_t at = detail::crash_magic.size();
    while (const auto n = note_at(bytes_, at)) {
      f(*n);
      at += detail::crash_note_header + detail::crash_padded(n->data.size());
    }
  }
  /** @brief Calls @p f with every `cpu`. */
  template <typename F> void each_cpu(F &&f) const noexcept {
    each([&f](const note &n) noexcept {
      if (n.kind != crash_note::cpu || n.data.size() < 8)
        return;
      cpu c;
      c.number = static_cast<unsigned>(detail::crash_get(n.data.first(4)));
      c.arch = static_cast<crash_arch>(detail::crash_get(n.data.subspan(4, 4)));
      c.registers = n.data.subspan(8);
      if (c.count() != 0 && c.count() >= detail::crash_registers(c.arch))
        f(c);
    });
  }
  /** @brief The first note of this kind that is text or an ID; empty if there is none. */
  [[nodiscard]] reloco::span<const std::uint8_t> first(crash_note kind) const noexcept {
    std::size_t at = detail::crash_magic.size();
    while (const auto n = note_at(bytes_, at)) {
      if (n->kind == kind)
        return n->data;
      at += detail::crash_note_header + detail::crash_padded(n->data.size());
    }
    return {};
  }

  /** @brief Reads memory as it was. False if any of it is not in the dump. */
  [[nodiscard]] bool read_memory(std::uint64_t address, reloco::span<std::uint8_t> out) const noexcept {
    bool found = false;
    each([&found, address, out](const note &n) noexcept {
      if (found || n.kind != crash_note::memory || n.data.size() < 8)
        return;
      const std::uint64_t offset = address - detail::crash_get(n.data.first(8));
      const auto data = n.data.subspan(8);
      if (offset > data.size() || data.size() - offset < out.size())
        return;
      out.copy_from(data.subspan(static_cast<std::size_t>(offset), out.size()));
      found = true;
    });
    return found;
  }

  /**
   * @brief The calls that led to where @p from was, by the frame pointers in the dumped stack: calls @p f with the
   * address of each, the innermost first. Code compiled without `-fno-omit-frame-pointer` is not found; GDB, with
   * debug information and the core file of `scripts/crash_dump.py`, does better. On Arm and RISC-V the second may be a
   * place in the first function again: what its last call returned to.
   */
  template <typename F> void backtrace(const cpu &from, F &&f, unsigned limit = 32) const noexcept {
    detail::crash_layout l = detail::crash_layout_of(from.arch);
    if (from.arch == crash_arch::arm && (from.get(16) & gdb_arm::thumb) != 0)
      l.frame_pointer = 7;
    const auto call = [&from](std::uint64_t to) noexcept { // within the call, not behind it
      return (from.arch == crash_arch::arm ? to & ~std::uint64_t{1} : to) - 1;
    };
    f(from.pc());
    std::uint64_t frame = from.get(l.frame_pointer);
    // In a function that has not made a call yet, the return address is still only in its register.
    const std::uint64_t link = l.link < 0 ? 0 : from.get(static_cast<unsigned>(l.link));
    auto up = caller(from.arch, l, frame);
    if (up && from.arch == crash_arch::arm && up->address != link && up->address - frame < 0x1'0000) {
      // The stack is no code: GCC's functions that call nobody save the frame pointer alone.
      f(call(link));
      frame = up->frame;
      up = caller(from.arch, l, frame);
    } else if (link != 0 && (!up || (up->address != link && link != from.pc())))
      f(call(link));
    for (unsigned n = 0; n < limit && up && up->address != 0; ++n) {
      f(call(up->address));
      if (up->frame <= frame)
        return; // stacks grow down: a caller's frame is above
      frame = up->frame;
      up = caller(from.arch, l, frame);
    }
  }

private:
  crash_dump() noexcept = default;

  [[nodiscard]] static reloco::optional<note> note_at(reloco::span<const std::uint8_t> region RELOCO_LIFETIMEBOUND,
                                                      std::size_t at) noexcept {
    if (region.size() < at || region.size() - at < detail::crash_note_header)
      return reloco::nullopt;
    const auto header = region.subspan(at, detail::crash_note_header);
    const std::uint64_t size = detail::crash_get(header.subspan(4, 4));
    const auto rest = region.subspan(at + detail::crash_note_header);
    if (size > rest.size())
      return reloco::nullopt;
    const auto data = rest.first(static_cast<std::size_t>(size));
    const auto kind = static_cast<crash_note>(detail::crash_get(header.first(4)));
    if (kind == crash_note::none || detail::crash_crc(header.first(8), data) != detail::crash_get(header.subspan(8, 4)))
      return reloco::nullopt;
    return note{kind, data};
  }
  struct return_to {
    std::uint64_t frame = 0;
    std::uint64_t address = 0;
  };
  /** What the function with this frame pointer has saved of its caller. */
  [[nodiscard]] reloco::optional<return_to> caller(crash_arch arch, const detail::crash_layout &l,
                                                   std::uint64_t frame) const noexcept {
    return_to to;
    if (!word(frame + static_cast<std::uint64_t>(std::int64_t{l.previous_offset}), l.word, to.frame))
      return reloco::nullopt;
    if (arch == crash_arch::arm && to.frame != 0 && (to.frame <= frame || to.frame - frame > 0x10'0000)) {
      // No frame there: GCC's frame pointer is one word higher in A32 code, on the return address.
      to.address = to.frame;
      if (!word(frame - 4, l.word, to.frame))
        return reloco::nullopt;
      return to;
    }
    if (!word(frame + static_cast<std::uint64_t>(std::int64_t{l.return_offset}), l.word, to.address))
      return reloco::nullopt;
    return to;
  }
  [[nodiscard]] bool word(std::uint64_t at, std::size_t size, std::uint64_t &v) const noexcept {
    reloco::array<std::uint8_t, 8> b{};
    if (!read_memory(at, b.as_span().first(size)))
      return false;
    v = detail::crash_get(b.as_span().first(size));
    return true;
  }

  reloco::span<const std::uint8_t> bytes_{};
  bool complete_ = false;
};

struct crash_no_symbols {
  template <typename Print> void operator()(std::uint64_t, Print &&) const noexcept {}
};

/**
 * @brief Prints a dump for people: the reason, every CPU's registers and backtrace, and the log. @p print is
 * `void(reloco::string_view)`. @p symbol is `void(std::uint64_t address, Print &&print)`, and prints the name of what
 * is at an address if it knows one: from a `debug_symtab_view`, say.
 */
template <typename Print, typename Symbol = crash_no_symbols>
void print_crash_dump(const crash_dump &dump, Print &&print, Symbol &&symbol = Symbol{}) noexcept {
  const auto text = [&print](reloco::span<const std::uint8_t> bytes) noexcept {
    reloco::array<char, 64> piece{};
    while (!bytes.empty()) {
      const std::size_t n = bytes.size() < piece.size() ? bytes.size() : piece.size();
      for (std::size_t i = 0; i < n; ++i)
        piece[i] = static_cast<char>(bytes[i]);
      print(reloco::string_view(piece.data(), n));
      bytes = bytes.subspan(n);
    }
  };
  const auto hex = [&print](std::uint64_t v, int digits) noexcept {
    reloco::array<char, 16> s{};
    for (int i = digits; i-- > 0; v >>= 4)
      s[static_cast<std::size_t>(i)] = detail::hex_digits[v & 15];
    print(reloco::string_view(s.data(), static_cast<std::size_t>(digits)));
  };
  const auto small = [&print](unsigned v) noexcept {
    reloco::array<char, 10> s{};
    std::size_t at = s.size();
    do {
      s[--at] = static_cast<char>('0' + v % 10);
      v /= 10;
    } while (v != 0);
    print(reloco::string_view(s.data(), s.size()).substr(at));
  };

  print("crash: ");
  text(dump.first(crash_note::reason));
  print("\n");
  dump.each_cpu([&](const crash_dump::cpu &c) noexcept {
    const int digits = detail::crash_layout_of(c.arch).word == 8 ? 16 : 8;
    print("CPU ");
    small(c.number);
    print(":\n");
    for (unsigned n = 0; n < detail::crash_registers(c.arch); ++n) {
      const reloco::string_view name = crash_register_name(c.arch, n);
      print(reloco::string_view("        ").substr(name.size() < 8 ? name.size() : 8));
      print(name);
      print(" ");
      hex(c.get(n), digits);
      if (n % 4 == 3 || n + 1 == detail::crash_registers(c.arch))
        print("\n");
    }
    print("  calls:\n");
    dump.backtrace(c, [&](std::uint64_t at) noexcept {
      print("    ");
      hex(at, digits);
      print(" ");
      symbol(at, print);
      print("\n");
    });
  });
  const auto log = dump.first(crash_note::log);
  if (!log.empty()) {
    print("log:\n");
    text(log);
  }
  if (!dump.complete())
    print("(the dump is not complete)\n");
}

} // namespace structo::debug
