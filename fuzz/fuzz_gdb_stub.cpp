// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The GDB stub (debug/gdb_stub.hpp), which believes whatever comes over a serial line. The first byte picks the
// architecture and whether the others are the line as it is, or commands, one a line, that are put into packets here,
// so that the fuzzer does not have to find out about checksums.

#include "fuzz_common.hpp"

#include <structo/debug/gdb_stub.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/optional.hpp>

namespace {

using namespace structo::debug;
using structo_fuzz::check;

constexpr std::uint64_t ram = 0x8000'0000;

/** A machine with a little memory, whose debugger says what the input does, and lets go of it at the end. */
struct machine {
  reloco::span<const std::byte> line{};
  bool framed = false;
  mutable reloco::cell<std::size_t> at{std::size_t{0}};
  mutable reloco::cell<int> state{0}; // of the packet that is being made: outside, inside, and its last two digits
  mutable reloco::cell<std::uint8_t> sum{std::uint8_t{0}};
  mutable reloco::cell<std::size_t> last{std::size_t{0}};
  mutable reloco::array<reloco::cell<std::uint8_t>, 1024> memory{};

  [[nodiscard]] bool done() const noexcept { return at.get() >= line.size(); }
  static std::uint8_t digit(unsigned v) noexcept { return static_cast<std::uint8_t>(v < 10 ? '0' + v : 'a' + v - 10); }

  reloco::optional<std::uint8_t> get() const noexcept {
    if (done() && state.get() == 0) { // "detach", for as long as it takes
      constexpr reloco::string_view bye = "+$D#44";
      const std::size_t i = last.get();
      last.set((i + 1) % bye.size());
      return static_cast<std::uint8_t>(bye[i]);
    }
    if (!framed) {
      const auto c = std::to_integer<std::uint8_t>(line[at.get()]);
      at.set(at.get() + 1);
      return c;
    }
    switch (state.get()) {
    case 0:
      state.set(1);
      sum.set(0);
      return std::uint8_t{'$'};
    case 1: {
      const auto c = done() ? std::uint8_t{'\n'} : std::to_integer<std::uint8_t>(line[at.get()]);
      at.set(at.get() + 1);
      if (c == '\n') {
        state.set(2);
        return std::uint8_t{'#'};
      }
      sum.set(static_cast<std::uint8_t>(sum.get() + c));
      return c;
    }
    case 2:
      state.set(3);
      return digit(sum.get() >> 4);
    default:
      state.set(0);
      return digit(sum.get() & 15U);
    }
  }
  void put(std::uint8_t) const noexcept {}
  [[nodiscard]] static bool inside(std::uint64_t address, std::size_t size) noexcept {
    return address >= ram && address - ram <= 1024 && 1024 - (address - ram) >= size;
  }
  bool read_memory(std::uint64_t address, reloco::span<std::uint8_t> out) const noexcept {
    if (!inside(address, out.size()))
      return false;
    for (std::size_t i = 0; i < out.size(); ++i)
      out[i] = memory[static_cast<std::size_t>(address - ram) + i].get();
    return true;
  }
  bool write_memory(std::uint64_t address, reloco::span<const std::uint8_t> data) const noexcept {
    if (!inside(address, data.size()))
      return false;
    for (std::size_t i = 0; i < data.size(); ++i)
      memory[static_cast<std::size_t>(address - ram) + i].set(data[i]);
    return true;
  }
  void set_stepping(bool) const noexcept {}
  std::size_t hardware_slots(point_kind) const noexcept { return 2; }
  bool accepts(const hardware_point &) const noexcept { return true; }
  void load_points(reloco::span<const hardware_point> all) const noexcept {
    check(all.size() <= 32, "no more points than the stub has room for");
  }
  template <typename Print> bool command(reloco::string_view text, Print &&print) const noexcept {
    structo_fuzz::touch(text);
    print(text);
    return true;
  }
  void kill() const noexcept {}
};

template <typename Arch> void debug(reloco::span<const std::byte> line, bool framed) {
  machine m;
  m.line = line;
  m.framed = framed;
  gdb_stub<Arch, machine> stub(m);
  typename Arch::frame_type frame{};
  Arch::set(frame, Arch::pc_register, ram + 0x100);
  // Every stop takes at least one packet, or the debugger is gone.
  for (std::size_t stops = 0; !m.done(); ++stops) {
    check(stops <= line.size(), "the machine goes on only when it is told to");
    const bool step = stops % 2 != 0;
    (void)stub.enter(0, frame, {step ? stop_kind::step : stop_kind::breakpoint, gdb_signal::trap, 0});
  }
}

void run(reloco::span<const std::byte> data) {
  if (data.empty())
    return;
  const unsigned how = std::to_integer<unsigned>(data[0]);
  const auto line = data.subspan(1);
  const bool framed = (how & 0x80U) == 0;
  switch (how % 6) {
  case 0:
    return debug<gdb_arm64>(line, framed);
  case 1:
    return debug<gdb_arm>(line, framed);
  case 2:
    return debug<gdb_x86_64>(line, framed);
  case 3:
    return debug<gdb_riscv<std::uint64_t>>(line, framed);
  case 4:
    return debug<gdb_i386>(line, framed);
  default:
    return debug<gdb_riscv<std::uint32_t>>(line, framed);
  }
}

} // namespace

STRUCTO_FUZZ_TARGET(run)
