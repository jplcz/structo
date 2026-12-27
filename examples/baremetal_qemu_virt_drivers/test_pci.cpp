// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The PCI layer on QEMU's `edu` device (docs/specs/edu.rst in QEMU): registers, its MSI and its DMA engine.

#include "board.hpp"

#include <cstdint>

namespace {

using reg32 = structo::io_address<std::uint32_t, structo::device_io_space>;
using reg64 = structo::io_address<std::uint64_t, structo::device_io_space>;

alignas(64) volatile std::uint32_t dma_words[16];

} // namespace

void test_pci() noexcept {
  const structo::pci::device *edu = board::find(0x1234, 0x11E8);
  if (!board::check(edu != nullptr && edu->bars[0].cpu_address != 0, "pci: edu found behind its root port"))
    return;
  board::check(edu->where.bus != 0, "pci: edu has a bus number of its own");
  auto window = board::map(edu->bars[0].cpu_address, edu->bars[0].decoded.size);
  structo::io_space_ref<structo::device_io_space> regs(window);
  const auto id = regs.read(reg32{std::uint64_t{0}});
  board::check(id && (*id & 0xFF) == 0xED, "pci: edu identifies itself through its BAR");
  (void)regs.write(reg32{0x04}, 0x1234'5678u);
  const auto inverted = regs.read(reg32{0x04});
  board::check(inverted && *inverted == ~0x1234'5678u, "pci: edu inverts its liveness register");

  const structo::pci::function fn(board::config(), edu->where);
  const auto msi = fn.find_msi();
  const auto block = board::allocate_msi(edu->where, 1);
  if (!board::check(msi && *msi && block && fn.enable_msi(**msi, block->message) &&
                        fn.set_command(structo::pci::command::bus_master),
                    "pci: MSI enabled"))
    return;
  (void)regs.write(reg32{0x60}, 1u); // raise an interrupt
  board::check(board::wait_until([&] { return board::vector_hits[block->first] == 1; }), "pci: MSI delivered");
  (void)regs.write(reg32{0x64}, 1u); // acknowledge it

  // edu's DMA engine: RAM to its buffer at 0x4'0000 and back to other words. It only drives 28 address bits unless
  // run.sh says otherwise.
  for (unsigned i = 0; i < 8; ++i)
    dma_words[i] = 0xA5A5'0000u + i;
  const auto copy = [&regs](std::uint64_t from, std::uint64_t to, std::uint64_t command) {
    (void)regs.write(reg64{0x80}, from);
    (void)regs.write(reg64{0x88}, to);
    (void)regs.write(reg64{0x90}, std::uint64_t{32});
    (void)regs.write(reg64{0x98}, command | 1);
    return board::wait_until([&regs] {
      const auto busy = regs.read(reg64{0x98});
      return busy && (*busy & 1) == 0;
    });
  };
  const auto ram = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&dma_words[0]));
  const bool copied = copy(ram, 0x4'0000, 0) && copy(0x4'0000, ram + 32, 2);
  board::check(copied && dma_words[8] == 0xA5A5'0000u && dma_words[15] == 0xA5A5'0007u, "pci: DMA both ways");
  (void)fn.disable_msi(**msi);
}
