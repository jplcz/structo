// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "pci_config_sim.hpp"
#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/arch/x86/pci_config_port.hpp>
#include <structo/mmio_space.hpp>
#include <structo/pci/config_space.hpp>
#include <structo/pci/enumerate.hpp>
#include <structo/pci/fdt_ranges.hpp>
#include <structo/pci/function.hpp>

#include <reloco/array.hpp>
#include <reloco/external_vector.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/span.hpp>

#include <cstdint>

using namespace structo;
using pci::bar_kind;
using pci::window_kind;

namespace {

/** Register accesses recorded instead of made: what the ECAM window and the x86 ports see. */
struct recorder {
  reloco::array<std::uint32_t, 4> values{};
  std::uint64_t last = 0;
  std::uint32_t select = 0;
  int depth = 0;

  std::uint32_t read(std::uint64_t a) {
    last = a;
    return a == 0xCFC || a == 0xCFD || a == 0xCFE || a == 0xCFF ? select : static_cast<std::uint32_t>(a);
  }
  void write(std::uint64_t a, std::uint32_t v) {
    last = a;
    if (a == 0xCF8)
      select = v;
    values[0] = v;
  }
};

class RELOCO_OWNER Pci : public ::testing::Test {
protected:
  /** Two devices on the root bus, a root port with a switch behind it: upstream, two downstream ports, two devices. */
  void SetUp() override {
    host = sim->add(-1, 0, 0, 0x1B36, 0x0008, 0x060000);
    nic = sim->add(-1, 1, 0, 0x1AF4, 0x1041, 0x020000);
    sim->set_bar(nic, 0, 1, 0x20);     // I/O
    sim->set_bar(nic, 1, 0, 0x1000);   // 32-bit memory
    sim->set_bar(nic, 4, 0xC, 0x4000); // 64-bit prefetchable
    root_port = sim->add_bridge(-1, 2, 4);
    upstream = sim->add_bridge(root_port, 0, 5);
    down0 = sim->add_bridge(upstream, 0, 6);
    down1 = sim->add_bridge(upstream, 1, 6);
    nvme = sim->add(down0, 0, 0, 0x1B36, 0x0010, 0x010802);
    sim->set_bar(nvme, 0, 4, 0x4000); // 64-bit, not prefetchable: must stay below 4 GiB
    gpu = sim->add(down1, 0, 0, 0x1234, 0x1111, 0x030000);
    sim->set_bar(gpu, 0, 0xC, 0x100'0000);
    sim->set_bar(gpu, 2, 0, 0x1000);
    audio = sim->add(down1, 0, 3, 0x1234, 0x2222, 0x040300); // function 3 of the same device
    sim->set_bar(audio, 0, 0, 0x4000);
    sim->functions[static_cast<std::size_t>(gpu)].regs[0x0E] = 0x80;
  }

  /** The device with this ID; fails the test, and gives an empty one, if there is none. */
  const pci::device &find(std::uint16_t device_id) const RELOCO_LIFETIMEBOUND {
    for (std::size_t i = 0; i < devices.size(); ++i)
      if (devices[i].device_id == device_id)
        return devices[i];
    ADD_FAILURE() << "no device " << device_id;
    return missing;
  }

  const test_cell<pci_sim> sim{};
  pci::config_ref config{*sim};
  const pci::device missing{};
  reloco::array<pci::device, 16> storage{};
  reloco::external_vector<pci::device> devices{reloco::span<pci::device>(storage)};
  int host = 0, nic = 0, root_port = 0, upstream = 0, down0 = 0, down1 = 0, nvme = 0, gpu = 0, audio = 0;
  static constexpr reloco::array<pci::host_window, 3> windows{{
      {window_kind::io, 0, 0x3EFF'0000, 0x1'0000},
      {window_kind::memory32, 0x1000'0000, 0x1000'0000, 0x2EFF'0000},
      {window_kind::memory64, 0x80'0000'0000, 0x80'0000'0000, 0x80'0000'0000},
  }};
};

} // namespace

template <> struct structo::io_space_traits<recorder> {
  static reloco::result<std::uint8_t> read8(recorder &r, std::uint64_t a) noexcept {
    return static_cast<std::uint8_t>(r.read(a));
  }
  static reloco::result<std::uint16_t> read16(recorder &r, std::uint64_t a) noexcept {
    return static_cast<std::uint16_t>(r.read(a));
  }
  static reloco::result<std::uint32_t> read32(recorder &r, std::uint64_t a) noexcept { return r.read(a); }
  static reloco::result<std::uint64_t> read64(recorder &r, std::uint64_t a) noexcept { return r.read(a); }
  static reloco::result<void> write8(recorder &r, std::uint64_t a, std::uint8_t v) noexcept {
    r.write(a, v);
    return {};
  }
  static reloco::result<void> write16(recorder &r, std::uint64_t a, std::uint16_t v) noexcept {
    r.write(a, v);
    return {};
  }
  static reloco::result<void> write32(recorder &r, std::uint64_t a, std::uint32_t v) noexcept {
    r.write(a, v);
    return {};
  }
  static reloco::result<void> write64(recorder &r, std::uint64_t a, std::uint64_t v) noexcept {
    r.write(a, static_cast<std::uint32_t>(v));
    return {};
  }
};

TEST_F(Pci, AddressesRoundTripThroughTheRequesterId) {
  const pci::address a{0x12, 0x1F, 5};
  EXPECT_EQ(a.requester_id(), 0x12FD);
  EXPECT_EQ(pci::address::from_requester_id(0x12FD), a);
  EXPECT_EQ(pci::config_address<std::uint32_t>(a, 0x104).value, (0x12FDu << 12) | 0x104u);
}

TEST_F(Pci, EcamStartsAtItsFirstBus) {
  recorder rec;
  io_space_ref<device_io_space> regs(rec);
  pci::ecam<> window(regs, 0x1000'0000, 0x20, 0x2F);
  pci::config_ref ref(window);
  ASSERT_TRUE(ref.read(pci::config_address<std::uint32_t>({0x21, 1, 2}, 0x10)));
  EXPECT_EQ(rec.last, 0x1000'0000u + 0x10'0000u + (0x0Au << 12) + 0x10u);
  EXPECT_EQ(ref.read(pci::config_address<std::uint32_t>({0x1F, 0, 0}, 0)).error(), reloco::error::out_of_range);
  EXPECT_EQ(ref.read(pci::config_address<std::uint32_t>({0x30, 0, 0}, 0)).error(), reloco::error::out_of_range);
  EXPECT_EQ(ref.read(pci::config_address<std::uint32_t>({0x20, 0, 0}, 2)).error(), reloco::error::out_of_range);
}

TEST_F(Pci, X86PortsSelectTheRegisterFirst) {
  recorder rec;
  io_space_ref<port_io_space> io(rec);
  arch::x86::pci_config_port<> legacy(io);
  pci::config_ref ref(legacy);
  auto v = ref.read(pci::config_address<std::uint32_t>({1, 2, 3}, 0x3C));
  ASSERT_TRUE(v);
  EXPECT_EQ(*v, 0x8000'0000u | (1u << 16) | (2u << 11) | (3u << 8) | 0x3Cu);
  EXPECT_EQ(rec.last, 0xCFCu);
  ASSERT_TRUE(ref.write(pci::config_address<std::uint8_t>({1, 2, 3}, 0x3D), std::uint8_t{7}));
  EXPECT_EQ(rec.last, 0xCFDu);
  EXPECT_EQ(rec.select & 0xFF, 0x3Cu);
  // No extended configuration space, and nothing that crosses the data port.
  EXPECT_EQ(ref.read(pci::config_address<std::uint32_t>({0, 0, 0}, 0x100)).error(), reloco::error::out_of_range);
  EXPECT_EQ(ref.read(pci::config_address<std::uint32_t>({0, 0, 0}, 0x3E)).error(), reloco::error::out_of_range);
}

TEST_F(Pci, ScanNumbersBusesInTheOrderOfTheWalk) {
  ASSERT_TRUE(pci::scan(config, {}, devices));
  ASSERT_EQ(devices.size(), 9u);
  const pci::device &port = find(0x0001);
  EXPECT_EQ(port.secondary_bus, 1);
  EXPECT_EQ(port.subordinate_bus, 4);
  EXPECT_EQ(devices[3].secondary_bus, 2); // upstream port
  EXPECT_EQ(devices[3].subordinate_bus, 4);
  EXPECT_EQ(devices[3].parent, 2u);
  const pci::device &ssd = find(0x0010);
  EXPECT_EQ(ssd.where, (pci::address{3, 0, 0}));
  EXPECT_TRUE(ssd.matches(pci::class_code::nvme));
  EXPECT_EQ(ssd.bars[0].decoded.kind, bar_kind::memory64);
  EXPECT_EQ(ssd.bars[0].decoded.size, 0x4000u);
  const pci::device &sound = find(0x2222);
  EXPECT_EQ(sound.where, (pci::address{4, 0, 3})); // found through the multi-function bit, past empty functions
  EXPECT_EQ(find(0x1041).bars[0].decoded.size, 0x20u);
  EXPECT_EQ(find(0x1041).bars[0].decoded.kind, bar_kind::io);
  EXPECT_FALSE(find(0x1041).bars[5].decoded); // the upper half of BAR 4
  for (const sim_function &f : sim->functions)
    EXPECT_EQ(f.writes_while_decoding, 0u);
}

TEST_F(Pci, ScanReportsAFullTableAndTooFewBuses) {
  reloco::external_vector<pci::device> few{reloco::span<pci::device>(storage).first(4)};
  EXPECT_EQ(pci::scan(config, {}, few).error(), reloco::error::capacity_exceeded);
  pci::scan_options opts;
  opts.last_bus = 2;
  EXPECT_EQ(pci::scan(config, opts, devices).error(), reloco::error::resource_exhausted);
}

TEST_F(Pci, ResourcesFitTheirWindowsWithoutOverlap) {
  ASSERT_TRUE(pci::scan(config, {}, devices));
  ASSERT_TRUE(pci::assign_resources(config, windows, devices));
  for (std::size_t i = 0; i < devices.size(); ++i) {
    const pci::device &d = devices[i];
    for (std::size_t n = 0; n < 6; ++n) {
      const pci::device_bar &b = d.bars[n];
      if (!b.decoded)
        continue;
      ASSERT_NE(b.decoded.address, 0u) << d.device_id;
      EXPECT_EQ(b.decoded.address % b.decoded.size, 0u);
      auto now = pci::function(config, d.where).read_bar(static_cast<unsigned>(n));
      ASSERT_TRUE(now);
      EXPECT_EQ(now->address, b.decoded.address);
      // Inside every bridge window above it.
      const bool high = b.decoded.address >> 32 != 0;
      const auto k = static_cast<std::size_t>(b.decoded.kind == bar_kind::io ? window_kind::io
                                              : high                         ? window_kind::memory64
                                                                             : window_kind::memory32);
      for (std::size_t p = d.parent; p != pci::device::npos; p = devices[p].parent) {
        const pci::host_window &w = devices[p].windows[k];
        EXPECT_GE(b.decoded.address, w.bus_address);
        EXPECT_LE(b.decoded.address + b.decoded.size, w.bus_address + w.size);
      }
      for (std::size_t j = i; j < devices.size(); ++j)
        for (std::size_t m = j == i ? n + 1 : 0; m < 6; ++m) {
          const pci::device_bar &o = devices[j].bars[m];
          if (o.decoded && (o.decoded.kind == bar_kind::io) == (b.decoded.kind == bar_kind::io)) {
            EXPECT_TRUE(reloco::saturating_sum(b.decoded.address, b.decoded.size) <= o.decoded.address ||
                        reloco::saturating_sum(o.decoded.address, o.decoded.size) <= b.decoded.address);
          }
        }
    }
  }
  EXPECT_EQ(find(0x0010).bars[0].decoded.address >> 32, 0u);
  EXPECT_NE(find(0x1111).bars[0].decoded.address >> 32, 0u);
  // I/O bus addresses start at 0, the CPU sees them elsewhere.
  EXPECT_EQ(find(0x1041).bars[0].cpu_address, 0x3EFF'0000u + find(0x1041).bars[0].decoded.address);
  // The root port's memory window as its registers say it.
  const sim_function &rp = sim->functions[static_cast<std::size_t>(root_port)];
  const pci::host_window &w = devices[2].windows[1];
  EXPECT_EQ(std::uint64_t{rp.get(0x20, 2) & 0xFFF0} << 16, w.bus_address);
  EXPECT_EQ((std::uint64_t{rp.get(0x22, 2) & 0xFFF0} << 16) | 0xF'FFFF, w.bus_address + w.size - 1);
  const pci::host_window &p = devices[2].windows[2];
  EXPECT_EQ((std::uint64_t{rp.get(0x28, 4)} << 32) | (std::uint64_t{rp.get(0x24, 2) & 0xFFF0} << 16), p.bus_address);
  EXPECT_EQ(rp.regs[4] & 7, 7);
  EXPECT_EQ(sim->functions[static_cast<std::size_t>(nvme)].regs[4] & 7, 2); // decoding, not bus master
  // Doing it again gives the same addresses.
  const auto before = find(0x1111).bars[0].decoded.address;
  ASSERT_TRUE(pci::assign_resources(config, windows, devices));
  EXPECT_EQ(find(0x1111).bars[0].decoded.address, before);
}

TEST_F(Pci, MemoryThatDoesNotFitFailsBeforeAnythingIsProgrammed) {
  ASSERT_TRUE(pci::scan(config, {}, devices));
  const reloco::array<pci::host_window, 1> small{{{window_kind::memory32, 0x1000'0000, 0x1000'0000, 0x20'0000}}};
  EXPECT_EQ(pci::assign_resources(config, small, devices).error(), reloco::error::resource_exhausted);
  EXPECT_EQ(sim->functions[static_cast<std::size_t>(nvme)].get(0x10, 4) & ~0xFu, 0u);
  // Without a 64-bit or I/O window everything else goes below 4 GiB.
  const reloco::array<pci::host_window, 1> enough{{{window_kind::memory32, 0x1000'0000, 0x9000'0000, 0x1000'0000}}};
  ASSERT_TRUE(pci::assign_resources(config, enough, devices));
  EXPECT_EQ(find(0x1111).bars[0].decoded.address >> 32, 0u);
  EXPECT_EQ(find(0x1111).bars[0].cpu_address, find(0x1111).bars[0].decoded.address + 0x8000'0000);
  EXPECT_EQ(find(0x1041).bars[0].cpu_address, 0u);
}

TEST_F(Pci, FirmwareAssignmentsAreKept) {
  ASSERT_TRUE(pci::scan(config, {}, devices));
  ASSERT_TRUE(pci::assign_resources(config, windows, devices));
  const auto address = find(0x0010).bars[0].decoded.address;
  devices.clear();
  pci::scan_options keep;
  keep.assign_buses = false;
  ASSERT_TRUE(pci::scan(config, keep, devices));
  ASSERT_EQ(devices.size(), 9u);
  EXPECT_EQ(find(0x0010).bars[0].decoded.address, address);
  EXPECT_EQ(find(0x0010).bars[0].cpu_address, 0u);
  pci::locate_resources(windows, devices);
  EXPECT_EQ(find(0x0010).bars[0].cpu_address, address);
  EXPECT_EQ(sim->functions[static_cast<std::size_t>(nvme)].regs[4] & 7, 2); // the command register is back
}

TEST_F(Pci, CapabilitiesAndMsi) {
  sim_function &f = sim->functions[static_cast<std::size_t>(nic)];
  f.put(0x06, 0x10, 2);
  f.regs[0x34] = 0x40;
  f.put(0x40, 0x5005, 2);                // MSI, next 0x50
  f.put(0x42, (1u << 7) | (3u << 1), 2); // 64-bit, 8 messages
  f.put(0x50, 0x0011, 2);                // MSI-X, last
  f.put(0x52, 4, 2);                     // 5 vectors
  f.put(0x54, 0x2001, 4);
  f.put(0x58, 0x3001, 4);
  const pci::function fn(config, {0, 1, 0});
  auto msi = fn.find_msi();
  ASSERT_TRUE(msi && *msi);
  EXPECT_EQ((*msi)->vectors_log2, 3);
  EXPECT_FALSE(fn.enable_msi(**msi, {0x1'0000'0000, 0x41}, 1)); // the vector goes in the low bit
  EXPECT_FALSE(fn.enable_msi(**msi, {0x1'0000'0000, 0x40}, 4));
  ASSERT_TRUE(fn.enable_msi(**msi, {0x1'0000'0040, 0x40}, 2));
  EXPECT_EQ(f.get(0x44, 4), 0x40u);
  EXPECT_EQ(f.get(0x48, 4), 1u);
  EXPECT_EQ(f.get(0x4C, 2), 0x40u);
  EXPECT_EQ(f.get(0x42, 2) & 0x71u, 0x21u);
  EXPECT_NE(f.get(0x04, 2) & pci::command::interrupt_disable, 0u);
  ASSERT_TRUE(fn.disable_msi(**msi));
  EXPECT_EQ(f.get(0x42, 2) & 1u, 0u);

  auto msix = fn.find_msix();
  ASSERT_TRUE(msix && *msix);
  EXPECT_EQ((*msix)->vectors, 5);
  EXPECT_EQ((*msix)->table_bar, 1);
  EXPECT_EQ((*msix)->table_offset, 0x2000u);
  EXPECT_EQ((*msix)->pending_offset, 0x3000u);
  ASSERT_TRUE(fn.enable_msix(**msix, true));
  EXPECT_EQ(f.get(0x52, 2), 0xC004u);

  auto none = fn.find_capability(pci::capability::power_management);
  ASSERT_TRUE(none);
  EXPECT_FALSE(*none);
  f.regs[0x51] = 0x40; // a list that loops
  none = fn.find_capability(pci::capability::power_management);
  ASSERT_TRUE(none);
  EXPECT_FALSE(*none);
}

TEST_F(Pci, ExtendedCapabilities) {
  sim_function &f = sim->functions[static_cast<std::size_t>(nic)];
  f.put(0x100, 0x1401'0001, 4);
  f.put(0x140, 0x0001'000F, 4);
  const pci::function fn(config, {0, 1, 0});
  auto ats = fn.find_extended_capability(pci::extended_capability::address_translation_services);
  ASSERT_TRUE(ats && *ats);
  EXPECT_EQ(**ats, 0x140);
  auto acs = fn.find_extended_capability(pci::extended_capability::access_control_services);
  ASSERT_TRUE(acs);
  EXPECT_FALSE(*acs);
}

TEST_F(Pci, MsixTableProgramsAVectorMasked) {
  RELOCO_UNSAFE("the registers mapped here are the test's own memory") {
    reloco::array<std::uint32_t, 8> table{};
    table[7] = 1;
    mmio_space_backend window(table.data(), sizeof(table));
    io_space_ref<device_io_space> regs(window);
    pci::msix_table<> vectors(regs, 0, 2);
    ASSERT_TRUE(vectors.set(1, {0x1'0000'0040, 0x20}));
    EXPECT_EQ(table[4], 0x40u);
    EXPECT_EQ(table[5], 1u);
    EXPECT_EQ(table[6], 0x20u);
    EXPECT_EQ(table[7], 0u);
    ASSERT_TRUE(vectors.set_masked(1, true));
    EXPECT_EQ(table[7], 1u);
    EXPECT_EQ(vectors.set_masked(2, true).error(), reloco::error::out_of_range);
  }
}

TEST_F(Pci, FdtRanges) {
  // QEMU virt's `ranges`: I/O, 32-bit and 64-bit memory; and a configuration-space entry, skipped.
  constexpr reloco::array<std::uint32_t, 28> cells{0x0000'0000, 0,    0,           0,    0x4010'0000, 0,    0x1000'0000,
                                                   0x0100'0000, 0,    0,           0,    0x3EFF'0000, 0,    0x1'0000,
                                                   0x0200'0000, 0,    0x1000'0000, 0,    0x1000'0000, 0,    0x2EFF'0000,
                                                   0x0300'0000, 0x80, 0,           0x80, 0,           0x80, 0};
  reloco::array<std::byte, 112> bytes{};
  for (std::size_t i = 0; i < cells.size(); ++i)
    for (std::size_t b = 0; b < 4; ++b)
      bytes[i * 4 + b] = static_cast<std::byte>(cells[i] >> (24 - 8 * b));
  reloco::array<pci::host_window, 4> out_storage{};
  reloco::external_vector<pci::host_window> out{reloco::span<pci::host_window>(out_storage)};
  ASSERT_TRUE(pci::parse_fdt_ranges(bytes, 2, out));
  ASSERT_EQ(out.size(), 3u);
  EXPECT_EQ(out[0].kind, window_kind::io);
  EXPECT_EQ(out[0].cpu_address, 0x3EFF'0000u);
  EXPECT_EQ(out[1].size, 0x2EFF'0000u);
  EXPECT_EQ(out[2].kind, window_kind::memory64);
  EXPECT_EQ(out[2].bus_address, 0x80'0000'0000u);
  EXPECT_FALSE(pci::parse_fdt_ranges(reloco::span<const std::byte>(bytes).first(100), 2, out));
}

TEST_F(Pci, IntxSwizzle) {
  EXPECT_EQ(pci::swizzle_intx(1, 0), 1);
  EXPECT_EQ(pci::swizzle_intx(1, 3), 4);
  EXPECT_EQ(pci::swizzle_intx(4, 1), 1);
}
