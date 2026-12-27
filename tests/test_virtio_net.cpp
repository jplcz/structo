// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The two ends of virtio-net against each other in one process: virtio_net_driver over mmio_transport and
// pci_transport, virtio_net_function behind virtio_mmio_device and virtio_pci_device.

#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/dma_region.hpp>
#include <structo/pci/enumerate.hpp>
#include <structo/virtio/mmio_transport.hpp>
#include <structo/virtio/pci_transport.hpp>
#include <structo/virtio/virtio_mmio.hpp>
#include <structo/virtio/virtio_net.hpp>
#include <structo/virtio/virtio_net_driver.hpp>
#include <structo/virtio/virtio_pci.hpp>

#include <reloco/array.hpp>
#include <reloco/external_vector.hpp>
#include <reloco/optional.hpp>

#include <cstdint>

using namespace structo;
using namespace structo::virtio;

namespace {

/** Keeps the last frame the guest sent. */
struct capture_link {
  reloco::array<std::byte, 1600> last{};
  std::size_t size = 0;
  unsigned frames = 0;
  bool refuse = false;

  reloco::result<void> try_send(reloco::span<const std::byte> frame) noexcept {
    if (refuse)
      return reloco::unexpected(reloco::error::io_error);
    last.as_span().first(frame.size()).copy_from(frame);
    size = frame.size();
    ++frames;
    return {};
  }
};

using memory = direct_virtq_memory<dma_bus_space>;
using net_function = virtio_net_function<dma_bus_space, capture_link>;
using net_mmio = virtio_mmio_device<dma_bus_space, memory, net_function>;
using net_pci = virtio_pci_device<net_mmio>;

constexpr std::uint64_t ram_base = 0x4000'0000;

/** The host: guest RAM (shared by both ends) and the device. */
struct machine {
  machine() = default;
  machine(const machine &) = delete;
  machine &operator=(const machine &) = delete;

  struct alignas(64) ram_type {
    reloco::array<std::uint8_t, 0x20000> bytes{};
  };
  const test_cell<ram_type> ram{};
  memory mem{ram->bytes.as_span().as_writable_bytes(), phys_addr<void, dma_bus_space>{ram_base}};
  const test_cell<capture_link> link{};
  const test_cell<net_function> net{*link, reloco::array<std::uint8_t, 6>{0x52, 0x54, 0, 0x12, 0x34, 0x56}};
  const test_cell<net_mmio> mmio{mem, *net};
  const test_cell<net_pci> pci{*mmio, pci_identity{0x02'00'00, 1}};

  dma_region dma() const { return dma_region(ram->bytes.as_span(), phys_addr<void, dma_bus_space>{ram_base}); }
};

/** An io_space_ref backend over a device's byte-span interface. */
template <typename Access> struct device_window {
  machine &m;
};
struct mmio_access {
  static reloco::result<void> read(machine &m, std::uint64_t a, reloco::span<std::byte> d) {
    return m.mmio->try_read(a, d);
  }
  static reloco::result<void> write(machine &m, std::uint64_t a, reloco::span<const std::byte> s) {
    return m.mmio->try_write(a, s);
  }
};
struct bar_access {
  static reloco::result<void> read(machine &m, std::uint64_t a, reloco::span<std::byte> d) {
    const auto at = m.pci->bar_address();
    return at && a >= *at ? m.pci->bar_read(a - *at, d) : reloco::unexpected(reloco::error::page_fault);
  }
  static reloco::result<void> write(machine &m, std::uint64_t a, reloco::span<const std::byte> s) {
    const auto at = m.pci->bar_address();
    return at && a >= *at ? m.pci->bar_write(a - *at, s) : reloco::unexpected(reloco::error::page_fault);
  }
};
struct config_access {
  static reloco::result<void> read(machine &m, std::uint64_t a, reloco::span<std::byte> d) {
    if (a >> 12 == 0) {
      m.pci->config_read(static_cast<std::uint32_t>(a), d);
    } else {
      for (std::byte &b : d)
        b = std::byte{0xFF};
    }
    return {};
  }
  static reloco::result<void> write(machine &m, std::uint64_t a, reloco::span<const std::byte> s) {
    if (a >> 12 == 0)
      m.pci->config_write(static_cast<std::uint32_t>(a), s);
    return {};
  }
};

} // namespace

template <typename Access> struct structo::io_space_traits<device_window<Access>> {
  using backend = device_window<Access>;
  template <typename T> static reloco::result<T> get(backend &w, std::uint64_t a) noexcept {
    reloco::array<std::byte, sizeof(T)> raw{};
    RELOCO_RETURN_IF_ERROR(Access::read(w.m, a, raw.as_span()));
    return load_le<T>(raw.as_span());
  }
  template <typename T> static reloco::result<void> put(backend &w, std::uint64_t a, T v) noexcept {
    reloco::array<std::byte, sizeof(T)> raw{};
    store_le<T>(raw.as_span(), v);
    return Access::write(w.m, a, raw.as_span());
  }
  static reloco::result<std::uint8_t> read8(backend &w, std::uint64_t a) noexcept { return get<std::uint8_t>(w, a); }
  static reloco::result<std::uint16_t> read16(backend &w, std::uint64_t a) noexcept { return get<std::uint16_t>(w, a); }
  static reloco::result<std::uint32_t> read32(backend &w, std::uint64_t a) noexcept { return get<std::uint32_t>(w, a); }
  static reloco::result<std::uint64_t> read64(backend &w, std::uint64_t a) noexcept { return get<std::uint64_t>(w, a); }
  static reloco::result<void> write8(backend &w, std::uint64_t a, std::uint8_t v) noexcept { return put(w, a, v); }
  static reloco::result<void> write16(backend &w, std::uint64_t a, std::uint16_t v) noexcept { return put(w, a, v); }
  static reloco::result<void> write32(backend &w, std::uint64_t a, std::uint32_t v) noexcept { return put(w, a, v); }
  static reloco::result<void> write64(backend &w, std::uint64_t a, std::uint64_t v) noexcept { return put(w, a, v); }
};

namespace {

/** What is the same whatever the bus: the driver at @p t against the device in @p m. */
template <typename Transport> void exercise(const machine &m, const Transport &t, const virtio_net_options &opts) {
  using driver = virtio_net_driver<Transport, 8>;
  static_assert(driver::dma_bytes() <= 0x20000);
  typename driver::workspace work;
  auto made = driver::try_create(t, work, m.dma(), opts);
  ASSERT_TRUE(made) << reloco::error_name(made.error());
  driver &drv = *made;
  m.link->frames = 0;

  EXPECT_EQ(drv.read_mac(), (reloco::array<std::uint8_t, 6>{0x52, 0x54, 0, 0x12, 0x34, 0x56}));
  EXPECT_TRUE(drv.link_up());
  m.net->set_link_up(false);
  EXPECT_FALSE(drv.link_up());

  reloco::array<std::uint8_t, 1514> frame{};
  for (std::size_t i = 0; i < frame.size(); ++i)
    frame[i] = static_cast<std::uint8_t>(i * 7);
  // More frames than buffers, so they are reused; every size up to the largest.
  for (std::size_t n = 0; n < 40; ++n) {
    const std::size_t size = n == 39 ? frame.size() : 60 + n * 11;
    ASSERT_TRUE(drv.tx_submit(reloco::span<const std::uint8_t>(frame.as_span().first(size)))) << n;
    ASSERT_EQ(m.link->frames, n + 1);
    ASSERT_EQ(m.link->size, size);
    EXPECT_EQ(m.link->last[size - 1], static_cast<std::byte>(frame[size - 1]));
  }
  const reloco::array<std::uint8_t, 1515> too_long{};
  EXPECT_FALSE(drv.tx_submit(too_long));
  m.link->refuse = true;
  EXPECT_TRUE(drv.tx_submit(reloco::span<const std::uint8_t>(frame.as_span().first(60))));
  EXPECT_EQ(m.net->stats().send_dropped, 1u);

  EXPECT_EQ(drv.rx_peek().error(), reloco::error::try_again);
  for (std::size_t n = 0; n < 30; ++n) {
    const std::size_t size = n == 29 ? frame.size() : 60 + n;
    ASSERT_TRUE(m.net->try_input(frame.as_span().first(size).as_bytes()));
    ASSERT_TRUE(m.mmio->try_kick(0));
    const auto got = drv.rx_peek();
    ASSERT_TRUE(got) << n;
    ASSERT_EQ(got->size(), size);
    EXPECT_EQ((*got)[size - 1], frame[size - 1]);
    drv.rx_release();
  }
  // Frames beyond the posted buffers wait on the host until the guest frees some.
  for (int n = 0; n < 8; ++n) {
    ASSERT_TRUE(m.net->try_input(frame.as_span().first(64).as_bytes()));
    ASSERT_TRUE(m.mmio->try_kick(0));
  }
  EXPECT_EQ(m.net->pending_input(), 0u);
  ASSERT_TRUE(m.net->try_input(frame.as_span().first(64).as_bytes()));
  ASSERT_TRUE(m.mmio->try_kick(0));
  EXPECT_EQ(m.net->pending_input(), 1u);
  ASSERT_TRUE(drv.rx_peek());
  drv.rx_release();
  ASSERT_TRUE(m.mmio->try_kick(0));
  EXPECT_EQ(m.net->pending_input(), 0u);

  ASSERT_TRUE(drv.stop());
  EXPECT_EQ(m.mmio->status(), 0u);
}

class VirtioNet : public ::testing::Test {
protected:
  const test_cell<machine> m{};
};

} // namespace

TEST_F(VirtioNet, OverMmio) {
  device_window<mmio_access> window{*m};
  io_space_ref<device_io_space> regs(window);
  auto t = mmio_transport<>::try_create(regs);
  ASSERT_TRUE(t);
  exercise(*m, *t, {});
}

TEST_F(VirtioNet, OverPciWithMsix) {
  device_window<config_access> config_window{*m};
  pci::config_ref config(config_window);
  reloco::array<pci::device, 2> storage{};
  reloco::external_vector<pci::device> devices{reloco::span<pci::device>(storage)};
  ASSERT_TRUE(pci::scan(config, {}, devices));
  ASSERT_EQ(devices.size(), 1u);
  EXPECT_EQ(devices[0].vendor_id, 0x1AF4);
  EXPECT_EQ(devices[0].device_id, 0x1041);
  EXPECT_EQ(devices[0].bars[0].decoded.size, net_pci::bar_size);
  EXPECT_TRUE(devices[0].bars[0].decoded.prefetchable);
  EXPECT_FALSE(m->pci->bar_address());
  const reloco::array<pci::host_window, 1> windows{
      {{pci::window_kind::memory64, 0x80'0000'0000, 0x80'0000'0000, 0x1000'0000}}};
  ASSERT_TRUE(pci::assign_resources(config, windows, devices));
  const std::uint64_t bar = devices[0].bars[0].cpu_address;
  ASSERT_TRUE(m->pci->bar_address());
  EXPECT_EQ(m->pci->bar_address().value_or(0), bar);

  // The transport's offsets are relative to the BAR.
  struct relative {
    static reloco::result<void> read(machine &h, std::uint64_t a, reloco::span<std::byte> d) {
      return h.pci->bar_read(a, d);
    }
    static reloco::result<void> write(machine &h, std::uint64_t a, reloco::span<const std::byte> s) {
      return h.pci->bar_write(a, s);
    }
  };
  device_window<relative> bar_window{*m};
  io_space_ref<device_io_space> bar_regs(bar_window);
  const pci::function fn(config, devices[0].where);
  const auto msix = fn.find_msix();
  ASSERT_TRUE(msix && *msix);
  EXPECT_EQ((*msix)->vectors, 4);
  pci::msix_table<> table(bar_regs, (*msix)->table_offset, (*msix)->vectors);
  ASSERT_TRUE(table.set(0, {0x800'0040, 0x20}));
  ASSERT_TRUE(table.set(1, {0x1'0800'0040, 0x21}));
  ASSERT_TRUE(fn.enable_msix(**msix));
  ASSERT_TRUE(fn.set_command(pci::command::bus_master));

  pci_transport<>::bar_regs bars{};
  EXPECT_EQ(pci_transport<>::try_create(fn, bars).error(), reloco::error::empty_pointer);
  bars[0] = bar_regs;
  auto t = pci_transport<>::try_create(fn, bars);
  ASSERT_TRUE(t);
  EXPECT_EQ(t->device_type().value(), 1u);
  EXPECT_EQ(t->queue_max_size(2).value(), 0);

  using driver = virtio_net_driver<pci_transport<>, 8>;
  driver::workspace work;
  {
    virtio_net_options opts;
    opts.rx_vector = 0;
    opts.tx_vector = 1;
    auto drv = driver::try_create(*t, work, m->dma(), opts);
    ASSERT_TRUE(drv);
    const reloco::array<std::uint8_t, 60> outgoing{};
    ASSERT_TRUE(drv->tx_submit(outgoing));
    const auto sent = m->pci->take_message();
    ASSERT_TRUE(sent);
    EXPECT_EQ(sent->address, 0x1'0800'0040u);
    EXPECT_EQ(sent->data, 0x21u);
    EXPECT_FALSE(m->pci->take_message());
    // A masked vector stays pending until it is unmasked.
    ASSERT_TRUE(table.set_masked(0, true));
    const reloco::array<std::byte, 60> frame{};
    ASSERT_TRUE(m->net->try_input(frame));
    ASSERT_TRUE(m->pci->try_kick(0));
    EXPECT_FALSE(m->pci->take_message());
    EXPECT_EQ(bar_regs.read(io_address<std::uint32_t, device_io_space>{(*msix)->pending_offset}).value(), 1u);
    ASSERT_TRUE(table.set_masked(0, false));
    const auto received = m->pci->take_message();
    ASSERT_TRUE(received);
    EXPECT_EQ(received->data, 0x20u);
    // Another frame interrupts only once the driver has seen that the ring is empty.
    ASSERT_TRUE(drv->rx_peek());
    drv->rx_release();
    EXPECT_FALSE(drv->rx_peek());
    ASSERT_TRUE(m->net->try_input(frame));
    ASSERT_TRUE(m->pci->try_kick(0));
    EXPECT_TRUE(m->pci->take_message());
    // A vector the device does not have is refused.
    opts.rx_vector = 9;
    EXPECT_EQ(driver::try_create(*t, work, m->dma(), opts).error(), reloco::error::resource_exhausted);
  }
  ASSERT_TRUE(fn.disable_msix(**msix));
  ASSERT_TRUE(fn.set_command(0, pci::command::interrupt_disable));
  exercise(*m, *t, {});
}

TEST_F(VirtioNet, IntxIsRaisedAndAcknowledged) {
  device_window<mmio_access> window{*m};
  io_space_ref<device_io_space> regs(window);
  auto t = mmio_transport<>::try_create(regs);
  ASSERT_TRUE(t);
  using driver = virtio_net_driver<mmio_transport<>, 8>;
  driver::workspace work;
  virtio_net_options opts;
  opts.rx_vector = 0; // any vector: MMIO has one line for everything
  auto drv = driver::try_create(*t, work, m->dma(), opts);
  ASSERT_TRUE(drv);
  const reloco::array<std::byte, 60> frame{};
  ASSERT_TRUE(m->net->try_input(frame));
  ASSERT_TRUE(m->pci->try_kick(0));
  EXPECT_TRUE(m->pci->intx_asserted());
  EXPECT_EQ(t->acknowledge_interrupt().value(), mmio_reg::irq_used_buffer);
  EXPECT_FALSE(m->pci->intx_asserted());
}

TEST_F(VirtioNet, TransportsRefuseOtherDevices) {
  struct nothing {
    static reloco::result<void> read(machine &, std::uint64_t, reloco::span<std::byte> d) {
      for (std::byte &b : d)
        b = std::byte{0};
      return {};
    }
    static reloco::result<void> write(machine &, std::uint64_t, reloco::span<const std::byte>) { return {}; }
  };
  device_window<nothing> window{*m};
  io_space_ref<device_io_space> regs(window);
  EXPECT_EQ(mmio_transport<>::try_create(regs).error(), reloco::error::not_found);
  io_space_ref<pci::config_io_space> config(window);
  EXPECT_EQ(pci_transport<>::try_create(pci::function(config, {}), {}).error(), reloco::error::not_found);
}

TEST_F(VirtioNet, SetupFailsWithoutARequiredFeature) {
  device_window<mmio_access> window{*m};
  io_space_ref<device_io_space> regs(window);
  auto t = mmio_transport<>::try_create(regs);
  ASSERT_TRUE(t);
  EXPECT_EQ(begin_setup(*t, 0, std::uint64_t{1} << 3).error(), reloco::error::unsupported_operation);
  EXPECT_NE(t->status().value() & mmio_reg::status_failed, 0u);
  const auto features = begin_setup(*t, ~std::uint64_t{0} & ~(std::uint64_t{1} << feature_ring_packed));
  ASSERT_TRUE(features);
  EXPECT_NE(*features & (std::uint64_t{1} << net::feature_mac), 0u);
}

class DmaRegion : public ::testing::Test {};

TEST_F(DmaRegion, CutsAlignedPieces) {
  alignas(8) reloco::array<std::uint8_t, 256> bytes{};
  for (std::uint8_t &b : bytes)
    b = 0xEE;
  dma_region all(bytes.as_span(), phys_addr<void, dma_bus_space>{0x1008});
  const auto a = all.take_front(16, 64);
  ASSERT_TRUE(a);
  EXPECT_EQ(a->bus(), 0x1040u);
  EXPECT_EQ(a->load<std::uint64_t>(8), 0u);
  EXPECT_EQ(all.bus(), 0x1050u);
  EXPECT_EQ(all.size(), 256u - 0x48u);
  a->store<std::uint32_t>(4, 0x12345678);
  EXPECT_EQ(bytes[0x38 + 4], 0x78);
  EXPECT_EQ(all.take_front(256, 1).error(), reloco::error::out_of_range);
  EXPECT_EQ(a->bus_at(4), 0x1044u);
}
