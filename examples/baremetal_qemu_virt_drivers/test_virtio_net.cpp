// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// virtio-net over PCI: a packet to QEMU's user-mode network and its answer, first polled, then by MSI-X.

#include "board.hpp"

#include <structo/dma_region.hpp>
#include <structo/virtio/pci_transport.hpp>
#include <structo/virtio/virtio_net_driver.hpp>

#include <cstdint>

namespace {

using transport = structo::virtio::pci_transport<>;
using driver = structo::virtio::virtio_net_driver<transport>;

alignas(64) reloco::array<std::uint8_t, driver::dma_bytes()> dma_memory;
driver::workspace work;

structo::dma_region dma() noexcept {
  return structo::dma_region(dma_memory.as_span(),
                             structo::phys_addr<void, structo::dma_bus_space>{
                                 static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dma_memory.data()))});
}

/** Asks who has 10.0.2.2, the gateway of QEMU's user network. */
bool send_arp(driver &drv) noexcept {
  reloco::array<std::uint8_t, 60> f{};
  const auto mac = drv.read_mac();
  constexpr reloco::array<std::uint8_t, 10> arp{0x08, 0x06, 0, 1, 0x08, 0, 6, 4, 0, 1};
  for (std::size_t i = 0; i < 6; ++i) {
    f[i] = 0xFF;
    f[6 + i] = f[22 + i] = mac[i];
  }
  for (std::size_t i = 0; i < arp.size(); ++i)
    f[12 + i] = arp[i];
  constexpr reloco::array<std::uint8_t, 4> from{10, 0, 2, 15}, to{10, 0, 2, 2};
  for (std::size_t i = 0; i < 4; ++i) {
    f[28 + i] = from[i];
    f[38 + i] = to[i];
  }
  return static_cast<bool>(drv.tx_submit(reloco::span<const std::uint8_t>(f.as_span())));
}

/** Whether the gateway's answer is among the frames received. */
bool take_answer(driver &drv) noexcept {
  bool found = false;
  while (const auto f = drv.rx_peek()) {
    found = found || (f->size() >= 42 && (*f)[12] == 0x08 && (*f)[13] == 0x06 && (*f)[21] == 2 && (*f)[28] == 10 &&
                      (*f)[31] == 2);
    drv.rx_release();
  }
  return found;
}

} // namespace

void test_virtio_net() noexcept {
  const structo::pci::device *dev = board::find(0x1AF4, 0x1041);
  if (!board::check(dev != nullptr, "virtio-net: found on PCI"))
    return;
  const structo::pci::function fn(board::config(), dev->where);
  (void)fn.set_command(structo::pci::command::bus_master);

  reloco::array<structo::mmio_space_backend, 6> windows{};
  transport::bar_regs bars{};
  for (std::size_t i = 0; i < 6; ++i) {
    const auto &b = dev->bars[i];
    if (!b.decoded || b.decoded.kind == structo::pci::bar_kind::io)
      continue;
    windows[i] = board::map(b.cpu_address, b.decoded.size);
    bars[i] = structo::io_space_ref<structo::device_io_space>(windows[i]);
  }
  const auto t = transport::try_create(fn, bars);
  if (!board::check(static_cast<bool>(t), "virtio-net: register structures found"))
    return;
  {
    auto drv = driver::try_create(*t, work, dma());
    if (!board::check(static_cast<bool>(drv), "virtio-net: driver started"))
      return;
    const auto mac = drv->read_mac();
    board::check(mac[0] == 0x52 && mac[5] == 0x99, "virtio-net: MAC address");
    board::check(drv->link_up(), "virtio-net: link up");
    board::check(send_arp(*drv) && board::wait_until([&] { return take_answer(*drv); }),
                 "virtio-net: ARP answered (polled)");
    // Far more frames than buffers.
    bool all = true;
    for (int i = 0; i < 100 && all; ++i)
      all = send_arp(*drv) && board::wait_until([&] { return take_answer(*drv); });
    board::check(all, "virtio-net: 100 round trips");
    (void)drv->stop();
  }

  const auto msix = fn.find_msix();
  const auto block = board::allocate_msi(dev->where, 1);
  if (!board::check(msix && *msix && block, "virtio-net: MSI-X present"))
    return;
  structo::pci::msix_table<> table(bars[(*msix)->table_bar], (*msix)->table_offset, (*msix)->vectors);
  board::check(table.set(0, block->message) && fn.enable_msix(**msix), "virtio-net: MSI-X enabled");
  structo::virtio::virtio_net_options opts;
  opts.rx_vector = 0;
  auto drv = driver::try_create(*t, work, dma(), opts);
  if (!board::check(static_cast<bool>(drv), "virtio-net: restarted with an interrupt"))
    return;
  bool ok = true;
  for (std::uint32_t i = 0; i < 5 && ok; ++i) {
    (void)take_answer(*drv); // Finding the ring empty arms the interrupt.
    const std::uint32_t before = board::vector_hits[block->first];
    ok = send_arp(*drv) && board::wait_until([&] { return board::vector_hits[block->first] != before; }) &&
         take_answer(*drv);
  }
  board::check(ok, "virtio-net: ARP answered (MSI-X), five times");
  (void)drv->stop();
  (void)fn.disable_msix(**msix);
}
