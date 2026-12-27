// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file main.cpp
 * @brief A kernel for two CPUs of QEMU's virt board, Arm or RISC-V, or of a PC, that GDB debugs through
 * `structo::debug::gdb_stub`: over the serial port, or over the network with `STRUCTO_TEST_GDB_UDP`. test.py is GDB's
 * side.
 */

#include "runtime.hpp"

#if defined(__aarch64__) || defined(__arm__)
#include "board_arm.hpp"
#elif defined(__riscv)
#include "board_riscv.hpp"
#else
#include "board_x86.hpp"
#endif

#include <structo/debug/gdb_stub.hpp>

#include <reloco/guarded_mutex.hpp>
#include <reloco/spin_lock.hpp>

#include <cstdint>

#if defined(STRUCTO_TEST_GDB_UDP)
#include <structo/debug/gdb_udp_port.hpp>
#include <structo/dma_region.hpp>
#include <structo/virtio/mmio_transport.hpp>
#include <structo/virtio/virtio_net_driver.hpp>
#endif

extern "C" {
bool probe_copy(void *to, const void *from, unsigned long n);
void probe_failed();
void trap(unsigned long kind, board::frame *frame);
void kernel_main();
void second_main();
}

namespace {

namespace gdb_signal = structo::debug::gdb_signal;
using structo::debug::stop_kind;

#if defined(STRUCTO_TEST_GDB_UDP)
/** The virtio-net device with QEMU's user network. */
class network {
public:
  static constexpr bool reliable = false;
  using transport = structo::virtio::mmio_transport<>;
  using driver = structo::virtio::virtio_net_driver<transport>;
  using port = structo::debug::gdb_udp_port<driver>;

  bool open() noexcept {
    const structo::io_space_ref<structo::device_io_space> regs(window_);
    for (std::uint64_t slot = 0; slot < 32; ++slot) {
      const auto t = transport::try_create(regs, slot * 0x200);
      if (!t || t->device_type().value_or(0) != 1)
        continue;
      transport_.emplace(*t);
      auto d = driver::try_create(
          *transport_, work_,
          structo::dma_region(memory_.as_span(), structo::phys_addr<void, structo::dma_bus_space>{
                                                     reinterpret_cast<std::uintptr_t>(memory_.data())}));
      if (!d)
        return false;
      driver_.emplace(std::move(*d));
      port_.lock()->emplace(*driver_, structo::net::ipv4_address{10, 0, 2, 15});
      return true;
    }
    return false;
  }
  reloco::optional<std::uint8_t> get() const noexcept { return (*port_.lock())->get(); }
  void put(std::uint8_t c) const noexcept { (*port_.lock())->put(c); }
  void flush() const noexcept { (*port_.lock())->flush(); }

private:
  structo::mmio_space_backend window_{reinterpret_cast<void *>(0x0A00'0000), 0x4000};
  alignas(64) reloco::array<std::uint8_t, driver::dma_bytes()> memory_{};
  driver::workspace work_{};
  reloco::optional<transport> transport_{};
  reloco::optional<driver> driver_{};
  reloco::guarded_mutex<reloco::optional<port>, reloco::spin_lock> port_{};
};
using wire = network;
constexpr bool polled = true;
#else
constexpr bool polled = !board::port_interrupts;
struct wire {
  bool open() noexcept { return true; }
  reloco::optional<std::uint8_t> get() const noexcept { return board::uart_get(); }
  void put(std::uint8_t c) const noexcept { board::uart_put(c); }
};
#endif

struct target : board::hardware, wire {
  bool read_memory(std::uint64_t address, reloco::span<std::uint8_t> out) const noexcept {
    return probe_copy(out.data(), reinterpret_cast<const void *>(static_cast<std::uintptr_t>(address)), out.size());
  }
  bool write_memory(std::uint64_t address, reloco::span<const std::uint8_t> data) const noexcept {
    const auto at = static_cast<std::uintptr_t>(address);
    if (!probe_copy(reinterpret_cast<void *>(at), data.data(), data.size()))
      return false;
    board::code_written(at, data.size());
    return true;
  }
  void stop_cpus() const noexcept { board::stop_cpus(); }
  template <typename Print> bool command(reloco::string_view line, Print &&print) const noexcept {
    if (line != "cpu")
      return false;
    print(board::current_cpu() == 0 ? "the first\n" : "the second\n");
    return true;
  }
};

target the_target;
structo::debug::gdb_stub<board::arch, target, 2> stub(the_target);

} // namespace

/** Every exception and interrupt. */
void trap(unsigned long kind, board::frame *frame) {
  const auto first = reinterpret_cast<std::uintptr_t>(&probe_copy);
  const auto failed = reinterpret_cast<std::uintptr_t>(&probe_failed);
  const std::uint64_t pc = board::arch::get(*frame, board::arch::pc_register);
  const unsigned cpu = board::current_cpu();
  switch (board::what(kind)) {
  case board::event::exception: {
    if (pc >= first && pc < failed) { // the debugger's access to an address that is not there
      board::arch::set(*frame, board::arch::pc_register, failed);
      return;
    }
    const auto why = board::reason(kind);
    if (!why || !stub.enter(cpu, *frame, *why)) {
      rt::print("\nunexpected exception ");
      rt::print_hex(kind);
      rt::print(" at ");
      rt::print_hex(pc);
      rt::print("\n");
      platform::exit(101);
    }
    break;
  }
  case board::event::stop:
    stub.park(cpu, *frame);
    break;
  case board::event::port:
    if (stub.poll())
      (void)stub.enter(cpu, *frame, {stop_kind::interrupt, gdb_signal::interrupt, 0});
    break;
  case board::event::nothing:
    break;
  }
#if defined(__riscv)
  asm volatile("fence.i"); // breakpoints that came or went meanwhile
#endif
}

// ---- what GDB looks at ----

struct sample {
  int number;
  volatile int total;
};
sample the_sample{7, 0};
volatile std::uint32_t counter = 0;
volatile std::uint32_t second_ticks = 0;
volatile bool started = false;
volatile bool finished = false;

[[gnu::noinline]] int twice(int n) noexcept {
  asm volatile("");
  return 2 * n;
}

[[gnu::noinline]] void work(int i) noexcept {
  const int more = twice(i); // test.py steps from here
  the_sample.total = the_sample.total + more;
  board::atomic_add(&counter, 1);
}

[[gnu::noinline]] void second_loop() noexcept {
  for (;;)
    second_ticks = second_ticks + 1;
}

void kernel_main() {
  if (!the_target.open() || !board::begin_cpu(0))
    platform::exit(1);
  board::start_second_cpu();
  while (second_ticks == 0) {
  }
  board::mask_interrupts(true);
  started = true;
  board::breakpoint(); // waits for GDB
  board::mask_interrupts(false);
  for (int i = 1; !finished; ++i) {
    work(i);
    if (polled && stub.poll()) // no interrupt says that GDB wants something
      board::breakpoint();
    if (i % 1000 == 0) {
      board::mask_interrupts(true);
      stub.console("a thousand more\n");
      board::mask_interrupts(false);
    }
  }
  for (int i = 0; i < 10'000'000; ++i) // GDB may still have to say that it got the last answer
    asm volatile("");
  platform::exit(0);
}

void second_main() {
  if (!board::begin_cpu(1))
    platform::exit(2);
  second_loop();
}
