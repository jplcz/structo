// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// AHCI: a SATA disk whose first block run.sh wrote, read, written and read back, polled and with an MSI, and a CD.

#include "board.hpp"
#include "platform.hpp"

#include <structo/hw/ahci.hpp>
#include <structo/hw/block_device_ref.hpp>

#include <cstdint>

namespace {

struct env {
  std::uint64_t now_ms() const noexcept { return board::now_ms(); }
  void barrier() const noexcept { asm volatile("dsb sy" ::: "memory"); }
  void relax() const noexcept { asm volatile("yield"); }
};
using controller = structo::hw::ahci_controller<env>;
using port = structo::hw::ahci_port<env>;

alignas(4096) reloco::array<reloco::array<std::uint8_t, port::dma_bytes() + 1024>, 2> dma_memory;
alignas(64) reloco::array<std::byte, 200 * 1024> out, in;

structo::dma_region region(std::size_t i) noexcept {
  return structo::dma_region(dma_memory[i].as_span(),
                             structo::phys_addr<void, structo::dma_bus_space>{
                                 static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dma_memory[i].data()))});
}

/** Writes @p size bytes at @p lba and reads them back. */
bool round_trip(structo::hw::block_device_ref disk, std::uint64_t lba, std::size_t size, unsigned seed) noexcept {
  for (std::size_t i = 0; i < size; ++i) {
    out[i] = static_cast<std::byte>(i * 13 + (i >> 12) + seed);
    in[i] = std::byte{0};
  }
  if (!disk.try_write_blocks(lba, out.as_span().first(size)) || !disk.try_flush() ||
      !disk.try_read_blocks(lba, in.as_span().first(size)))
    return false;
  for (std::size_t i = 0; i < size; ++i)
    if (in[i] != out[i])
      return false;
  return true;
}

} // namespace

void test_ahci() noexcept {
  const structo::pci::device *dev = board::find_class(structo::pci::class_code::ahci);
  if (!board::check(dev != nullptr, "ahci: found on PCI"))
    return;
  const structo::pci::function fn(board::config(), dev->where);
  (void)fn.set_command(structo::pci::command::bus_master);
  auto window = board::map(dev->bars[5].cpu_address, dev->bars[5].decoded.size);
  structo::io_space_ref<structo::device_io_space> regs(window);
  const env e{};
  controller ahci(regs, e);
  if (!board::check(static_cast<bool>(ahci.start()), "ahci: controller started"))
    return;
  {
    port disk(ahci, 0, region(0));
    if (!board::check(static_cast<bool>(disk.start()), "ahci: disk identified"))
      return;
    board::check(disk.info().serial[0] == 's' && disk.info().serial[3] == 'a' && !disk.info().optical,
                 "ahci: serial number");
    structo::hw::block_device_ref ref(disk);
    board::check(ref.size_bytes() == 4u << 20, "ahci: size");
    board::check(ref.try_read_blocks(0, in.as_span().first(512)) && in[0] == std::byte{'s'} && in[3] == std::byte{'a'},
                 "ahci: first block read");
    board::check(round_trip(ref, 8, 512, 1) && round_trip(ref, 100, 8192, 2) && round_trip(ref, 1000, out.size(), 3),
                 "ahci: written and read back, up to 200 KiB");
    board::check(!ref.try_read_blocks(ref.block_count(), in.as_span().first(512)) &&
                     ref.try_read_blocks(0, in.as_span().first(512)),
                 "ahci: goes on after an error");

    port cd(ahci, 1, region(1));
    if (board::check(static_cast<bool>(cd.start()), "ahci: CD identified")) {
      structo::hw::block_device_ref disc(cd);
      board::check(disc.block_size() == 2048 && disc.size_bytes() == 1u << 20 && disc.is_read_only(), "ahci: CD size");
      board::check(disc.try_read_blocks(16, in.as_span().first(80 * 2048)) && in[0] == std::byte{'c'} &&
                       in[1] == std::byte{'d'},
                   "ahci: CD read");
      (void)cd.stop();
    }
    port none(ahci, 2, region(1));
    const auto absent = none.start();
    board::check(!absent && absent.error() == reloco::error::no_such_device, "ahci: nothing on the third port");
    board::check(static_cast<bool>(disk.stop()), "ahci: disk stopped");
  }

  const auto msi = fn.find_msi();
  const auto block = board::allocate_msi(dev->where, 1);
  if (!board::check(msi && *msi && block, "ahci: MSI present"))
    return;
  (void)fn.enable_msi(**msi, block->message);
  structo::hw::ahci_options opts;
  opts.interrupts = true;
  port disk(ahci, 0, region(0), opts);
  const bool started = static_cast<bool>(disk.start());
  structo::hw::block_device_ref ref(disk);
  const std::uint32_t before = board::vector_hits[block->first];
  board::check(started && round_trip(ref, 2000, 65536, 4) &&
                   board::wait_until([&] { return board::vector_hits[block->first] != before; }),
               "ahci: commands raise the MSI");
  (void)disk.stop();
  (void)fn.disable_msi(**msi);
}
