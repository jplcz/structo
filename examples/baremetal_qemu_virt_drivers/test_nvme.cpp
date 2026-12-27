// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// NVMe: a disk image whose first block run.sh wrote, read, written and read back, then once more with MSI-X on.

#include "board.hpp"
#include "platform.hpp"

#include <structo/hw/block_device_ref.hpp>
#include <structo/hw/nvme.hpp>

#include <cstdint>

namespace {

struct env {
  std::uint64_t now_ms() const noexcept { return board::now_ms(); }
  void barrier() const noexcept { asm volatile("dsb sy" ::: "memory"); }
  void relax() const noexcept { asm volatile("yield"); }
};
using controller = structo::hw::nvme_controller<env>;

alignas(4096) reloco::array<std::uint8_t, controller::dma_bytes()> dma_memory;
alignas(64) reloco::array<std::byte, 200 * 1024> out, in;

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

void test_nvme() noexcept {
  const structo::pci::device *dev = board::find_class(structo::pci::class_code::nvme);
  if (!board::check(dev != nullptr, "nvme: found on PCI"))
    return;
  const structo::pci::function fn(board::config(), dev->where);
  (void)fn.set_command(structo::pci::command::bus_master);
  auto window = board::map(dev->bars[0].cpu_address, dev->bars[0].decoded.size);
  structo::io_space_ref<structo::device_io_space> regs(window);
  const structo::dma_region dma(dma_memory.as_span(),
                                structo::phys_addr<void, structo::dma_bus_space>{
                                    static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dma_memory.data()))});
  const env e{};
  {
    controller nvme(regs, dma, e);
    if (!board::check(static_cast<bool>(nvme.start()), "nvme: controller started"))
      return;
    board::check(nvme.info().serial[0] == 's' && nvme.info().serial[6] == 'o', "nvme: serial number");
    auto disk = nvme.open_namespace(nvme.next_namespace(0).value_or(0));
    if (!board::check(static_cast<bool>(disk), "nvme: namespace opened"))
      return;
    structo::hw::block_device_ref ref(*disk);
    board::check(ref.size_bytes() == 4u << 20, "nvme: size");
    board::check(ref.try_read_blocks(0, in.as_span().first(512)) && in[0] == std::byte{'n'} && in[3] == std::byte{'e'},
                 "nvme: first block read");
    board::check(round_trip(ref, 8, 512, 1) && round_trip(ref, 100, 8192, 2) && round_trip(ref, 1000, out.size(), 3),
                 "nvme: written and read back, up to 200 KiB");
    board::check(static_cast<bool>(nvme.stop()), "nvme: shut down");
  }

  const auto msix = fn.find_msix();
  const auto block = board::allocate_msi(dev->where, 2);
  if (!board::check(msix && *msix && block, "nvme: MSI-X present"))
    return;
  auto table_window = board::map(dev->bars[(*msix)->table_bar].cpu_address, dev->bars[(*msix)->table_bar].decoded.size);
  structo::io_space_ref<structo::device_io_space> table_regs(table_window);
  structo::pci::msix_table<> table(table_regs, (*msix)->table_offset, (*msix)->vectors);
  auto io_message = block->message;
  io_message.data += 1;
  (void)table.set(0, block->message);
  (void)table.set(1, io_message);
  (void)fn.enable_msix(**msix);
  structo::hw::nvme_options opts;
  opts.io_vector = 1;
  controller nvme(regs, dma, e, opts);
  const bool started = static_cast<bool>(nvme.start());
  auto disk = nvme.open_namespace(1);
  if (!board::check(started && disk, "nvme: restarted with interrupts"))
    return;
  structo::hw::block_device_ref ref(*disk);
  const std::uint32_t before = board::vector_hits[block->first + 1];
  board::check(round_trip(ref, 2000, 65536, 4) &&
                   board::wait_until([&] { return board::vector_hits[block->first + 1] != before; }),
               "nvme: I/O completions raise MSI-X");
  (void)nvme.stop();
  (void)fn.disable_msix(**msix);
}
