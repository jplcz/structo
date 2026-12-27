// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file gdb_stub_linux_demo.cpp
 * @brief `structo::debug::gdb_stub` for x86-64 without a kernel: this Linux process takes its own exceptions as
 * signals and is debugged through its standard input and output.
 *
 *   gdb -ex 'target remote | ./gdb_stub_linux_demo' ./gdb_stub_linux_demo
 *
 * `gdb_stub_linux_demo.py` is a test of it, run by GDB.
 */

#include <structo/debug/gdb_stub.hpp>

#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <cstdint>
#include <cstdlib>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

namespace {

using arch = structo::debug::gdb_x86_64;
using frame = arch::frame_type;

struct process {
  const int memory = open_memory();

  static int open_memory() noexcept {
    RELOCO_UNSAFE("a string literal") { return ::open("/proc/self/mem", O_RDWR); }
  }

  reloco::optional<std::uint8_t> get() const noexcept {
    RELOCO_UNSAFE("poll and read use one local each") {
      pollfd p{0, POLLIN, 0};
      if (::poll(&p, 1, 100) <= 0)
        return reloco::nullopt;
      std::uint8_t c = 0;
      if (::read(0, &c, 1) != 1)
        ::_exit(3); // GDB is gone
      return c;
    }
  }
  void put(std::uint8_t c) const noexcept {
    RELOCO_UNSAFE("writes one local") {
      if (::write(1, &c, 1) != 1)
        ::_exit(3);
    }
  }
  bool read_memory(std::uint64_t address, reloco::span<std::uint8_t> out) const noexcept {
    RELOCO_UNSAFE("the span's own bounds; a bad address is an error") {
      return ::pread(memory, out.data(), out.size(), static_cast<off_t>(address)) == static_cast<ssize_t>(out.size());
    }
  }
  bool write_memory(std::uint64_t address, reloco::span<const std::uint8_t> data) const noexcept {
    RELOCO_UNSAFE("writes what GDB says where it says") {
      return ::pwrite(memory, data.data(), data.size(), static_cast<off_t>(address)) ==
             static_cast<ssize_t>(data.size());
    }
  }
};

const process the_process;
const structo::debug::gdb_stub<arch, process> stub(the_process);

/** Where the registers of a frame are in the kernel's. */
constexpr reloco::array<int, 16> places{REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RSI, REG_RDI, REG_RBP, REG_RSP,
                                        REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};

void on_signal(int number, siginfo_t *info, void *context) {
  RELOCO_UNSAFE("the signal's own context, which is this handler's until it returns") {
    greg_t *const regs = static_cast<ucontext_t *>(context)->uc_mcontext.gregs;
    frame f;
    for (std::size_t i = 0; i < places.size(); ++i)
      f.r[i] = static_cast<std::uint64_t>(regs[places[i]]);
    f.rip = static_cast<std::uint64_t>(regs[REG_RIP]);
    f.rflags = static_cast<std::uint64_t>(regs[REG_EFL]);
    f.segments[0] = static_cast<std::uint64_t>(regs[REG_CSGSFS]) & 0xFFFF;

    using structo::debug::stop_kind;
    structo::debug::stop_reason why{stop_kind::fault, static_cast<std::uint8_t>(number), 0};
    if (number == SIGTRAP)
      why.kind = info->si_code == TRAP_TRACE ? stop_kind::step : stop_kind::breakpoint;
    if (!stub.enter(0, f, why))
      ::_exit(4);

    for (std::size_t i = 0; i < places.size(); ++i)
      regs[places[i]] = static_cast<greg_t>(f.r[i]);
    regs[REG_RIP] = static_cast<greg_t>(f.rip);
    regs[REG_EFL] = static_cast<greg_t>(f.rflags);
  }
}

} // namespace

// What GDB looks at.
struct sample {
  int number;
  volatile int total;
};
sample the_sample{7, 0};

[[gnu::noinline]] int twice(int n) {
  RELOCO_UNSAFE("empty: keeps the call") { asm volatile(""); }
  return 2 * n;
}
[[gnu::noinline]] void work(int i) {
  RELOCO_UNSAFE("this process has one thread") { the_sample.total = the_sample.total + twice(i); }
}

int main() {
  RELOCO_UNSAFE("a demonstration of what can go wrong") {
    struct sigaction action{};
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO;
    for (const int s : {SIGTRAP, SIGSEGV, SIGILL, SIGFPE, SIGBUS})
      if (::sigaction(s, &action, nullptr) != 0)
        return 1;
    asm volatile("int3"); // waits for GDB
    for (int i = 1; i <= 5; ++i)
      work(i);
    int *volatile nowhere = nullptr;
    return *nowhere; // GDB is told
  }
}
