// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "pci_config_sim.hpp"
#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/hypervisor/pci_passthrough.hpp>
#include <structo/mmio_space.hpp>
#include <structo/pci/enumerate.hpp>
#include <structo/pci/function.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/external_vector.hpp>
#include <reloco/optional.hpp>

#include <cstdint>

using namespace structo;
using hypervisor::passthrough_change;

namespace {

/** The value of @p r, which must have one. */
template <typename T> T got(const reloco::result<T> &r) {
  EXPECT_TRUE(r);
  return r ? *r : T{};
}

struct test_env {
  reloco::cell<std::uint64_t> time{0};
  std::uint64_t now_ms() const noexcept {
    time.set(time.get() + 1);
    return time.get();
  }
  void relax() const noexcept {}
};

/** A device with memory and I/O BARs, and a list of capabilities of which some are not for a guest. */
class RELOCO_OWNER PciPassthrough : public ::testing::Test {
protected:
  void SetUp() override {
    device = sim->add(-1, 3, 0, 0x8086, 0x1533, 0x020000);
    sim->set_bar(device, 0, 0, 0x2'0000);    // 32-bit
    sim->set_bar(device, 1, 1, 0x20);        // I/O
    sim->set_bar(device, 2, 0xC, 0x10'0000); // 64-bit, prefetchable
    sim_function &f = function();
    f.regs[0x0E] = 0x80; // one of several functions
    f.regs[0x3C] = 11;
    f.regs[0x3D] = 1;
    f.put(0x2C, 0x0001'8086, 4);
    f.put(0x06, 0x10, 2);
    f.regs[0x34] = 0x40;
    f.put(0x40, 0x0003'5001, 4); // power management
    f.put(0x50, 0x0186'7005, 4); // MSI: 8 vectors, 64-bit, masks
    f.put(0x70, 0x0004'A011, 4); // MSI-X: 5 vectors
    f.put(0x74, 0x0000'3000, 4); // table in BAR 0
    f.put(0x78, 0x0000'2002, 4); // pending bits in BAR 2
    f.put(0xA0, 0x0002'E010, 4); // PCI Express
    f.put(0xA4, 0x1000'8000, 4); // function level reset
    f.put(0xE0, 0x0000'0013, 4); // advanced features: hidden
    f.put(0x100, 0x0001'0001, 4);

    ASSERT_TRUE(pci::scan(config, {}, *devices));
    const reloco::array<pci::host_window, 3> windows{{
        {pci::window_kind::io, 0x1000, 0x1000, 0x1000},
        {pci::window_kind::memory32, 0x1000'0000, 0x5'1000'0000, 0x1000'0000},
        {pci::window_kind::memory64, 0x80'0000'0000, 0x80'0000'0000, 0x8000'0000},
    }};
    ASSERT_TRUE(pci::assign_resources(config, windows.as_span(), *devices));
  }

  sim_function &function() const RELOCO_LIFETIMEBOUND { return sim->functions[static_cast<std::size_t>(device)]; }

  const test_cell<pci_sim> sim{};
  pci::config_ref config{*sim};
  const test_cell<reloco::array<pci::device, 4>> storage{};
  const test_cell<reloco::external_vector<pci::device>> devices{reloco::span<pci::device>(*storage)};
  int device = 0;
  const test_env env{};
};

std::uint32_t get(const hypervisor::passthrough_function &fn, std::uint32_t at, std::uint32_t size = 4) {
  const auto v = fn.read(at, size);
  EXPECT_TRUE(v);
  return v ? *v : 0xDEAD'BEEF;
}

TEST_F(PciPassthrough, ShowsIdentityAndSafeCapabilities) {
  hypervisor::passthrough_function fn(config, (*devices)[0]);
  ASSERT_TRUE(fn.start());
  EXPECT_EQ(get(fn, 0), 0x1533'8086u);
  EXPECT_EQ(get(fn, 0x0A, 2), 0x0200u);
  EXPECT_EQ(get(fn, 0x2C), 0x0001'8086u);
  EXPECT_EQ(get(fn, 0x0E, 1), 0u); // a single function
  EXPECT_EQ(get(fn, 0x3D, 1), 0u); // no INTx
  EXPECT_EQ(get(fn, 0x04, 2), 0u);
  EXPECT_EQ(get(fn, 0x100), 0u);
  reloco::array<std::uint32_t, 5> seen{};
  std::size_t count = 0;
  EXPECT_EQ(get(fn, 0x06, 2) & 0x10, 0x10u);
  for (std::uint32_t at = get(fn, 0x34, 1); at != 0 && count < 5; at = get(fn, at + 1, 1))
    seen[count++] = get(fn, at, 1);
  EXPECT_EQ(count, 4u);
  EXPECT_EQ(seen, (reloco::array<std::uint32_t, 5>{0x01, 0x05, 0x11, 0x10, 0}));
  EXPECT_EQ(get(fn, 0xE0), 0u);
  EXPECT_EQ(get(fn, 0xA4), 0x0000'8000u); // no function level reset
  EXPECT_EQ(get(fn, 0x52, 2), 0x0086u);   // MSI without masks
  EXPECT_EQ(fn.read(2, 4).error(), reloco::error::invalid_argument);
  EXPECT_EQ(fn.read(0x1000, 4).error(), reloco::error::invalid_argument);
  EXPECT_EQ(fn.read(0, 3).error(), reloco::error::invalid_argument);
}

TEST_F(PciPassthrough, LetsTheGuestPlaceItsBars) {
  hypervisor::passthrough_function fn(config, (*devices)[0]);
  ASSERT_TRUE(fn.start());
  const std::uint32_t host_bar0 = function().get(0x10, 4), host_bar2 = function().get(0x18, 4);
  auto size_of = [&fn](std::uint32_t at) {
    EXPECT_TRUE(fn.write(at, 4, 0xFFFF'FFFF));
    return get(fn, at);
  };
  EXPECT_EQ(size_of(0x10), 0xFFFE'0000u);
  EXPECT_EQ(size_of(0x14), 0u); // I/O
  EXPECT_EQ(size_of(0x18), 0xFFF0'000Cu);
  EXPECT_EQ(size_of(0x1C), 0xFFFF'FFFFu);
  EXPECT_EQ(size_of(0x20), 0u);
  EXPECT_EQ(size_of(0x30), 0u); // ROM

  EXPECT_EQ(got(fn.write(0x10, 4, 0xC001'2345)), passthrough_change::none); // rounded down
  EXPECT_EQ(got(fn.write(0x18, 4, 0x4000'0000)), passthrough_change::none);
  EXPECT_EQ(got(fn.write(0x1C, 4, 0x12)), passthrough_change::none);
  EXPECT_FALSE(fn.bar(0).enabled);
  EXPECT_EQ(got(fn.write(0x04, 2, 0x0002)), passthrough_change::memory);
  EXPECT_TRUE(fn.bar(0).enabled);
  EXPECT_EQ(fn.bar(0).guest_address, 0xC000'0000u);
  EXPECT_EQ(fn.bar(0).size, 0x2'0000u);
  EXPECT_EQ(fn.bar(0).host_address, (*devices)[0].bars[0].cpu_address);
  EXPECT_FALSE(fn.bar(1).enabled);
  EXPECT_EQ(fn.bar(2).guest_address, 0x12'4000'0000u);
  EXPECT_EQ(got(fn.write(0x1C, 4, 0x13)), passthrough_change::memory); // moved while decoding
  EXPECT_EQ(got(fn.write(0x1C, 4, 0x13)), passthrough_change::none);
  EXPECT_EQ(got(fn.write(0x04, 1, 0x00)), passthrough_change::memory);
  EXPECT_FALSE(fn.bar(2).enabled);
  // The function did not move, and answers its host all the time.
  EXPECT_EQ(function().get(0x10, 4), host_bar0);
  EXPECT_EQ(function().get(0x18, 4), host_bar2);
  EXPECT_EQ(function().get(0x04, 2) & 3, 2u);
}

TEST_F(PciPassthrough, GuestControlsDmaButNotInterruptPins) {
  hypervisor::passthrough_function fn(config, (*devices)[0]);
  ASSERT_TRUE(fn.start());
  EXPECT_EQ(function().get(0x04, 2) & 0x0407, 0x0402u);
  EXPECT_EQ(got(fn.write(0x04, 4, 0xFFFF'0004)), passthrough_change::none);
  EXPECT_EQ(get(fn, 0x04, 2), 0x0004u);
  EXPECT_EQ(function().get(0x04, 2) & 0x0407, 0x0406u);
  EXPECT_EQ(got(fn.write(0x04, 2, 0x0000)), passthrough_change::none);
  EXPECT_EQ(function().get(0x04, 2) & 0x0407, 0x0402u);
  EXPECT_TRUE(fn.write(0x3C, 1, 5));
  EXPECT_EQ(get(fn, 0x3C, 1), 5u);
  EXPECT_EQ(function().regs[0x3C], 11);
  // Power management and the link stay as they are.
  EXPECT_TRUE(fn.write(0x44, 2, 3));
  EXPECT_TRUE(fn.write(0xA8, 2, 0x8000));
  EXPECT_EQ(function().get(0x44, 2), 0u);
  EXPECT_EQ(function().get(0xA8, 2), 0u);
}

TEST_F(PciPassthrough, TranslatesMsi) {
  hypervisor::passthrough_function fn(config, (*devices)[0]);
  ASSERT_TRUE(fn.start());
  EXPECT_FALSE(fn.guest_msi());
  EXPECT_FALSE(fn.enable_msi({0x1000, 0}));
  EXPECT_EQ(got(fn.write(0x54, 4, 0xFEE0'1000)), passthrough_change::none);
  EXPECT_EQ(got(fn.write(0x58, 4, 0x1)), passthrough_change::none);
  EXPECT_EQ(got(fn.write(0x5C, 2, 0x4050)), passthrough_change::none);
  EXPECT_EQ(got(fn.write(0x52, 2, 0x0051)), passthrough_change::interrupts); // asks for 32 vectors, gets 8
  const auto wanted = fn.guest_msi();
  ASSERT_TRUE(wanted);
  EXPECT_EQ(wanted->message.address, 0x1'FEE0'1000u);
  EXPECT_EQ(wanted->message.data, 0x4050u);
  EXPECT_EQ(wanted->vectors_log2, 3);
  EXPECT_EQ(get(fn, 0x54), 0xFEE0'1000u);
  EXPECT_EQ(get(fn, 0x58), 1u);
  EXPECT_EQ(get(fn, 0x5C, 2), 0x4050u);
  EXPECT_EQ(get(fn, 0x52, 2), 0x00B7u);
  EXPECT_EQ(function().get(0x52, 2) & 1, 0u); // the host decides
  ASSERT_TRUE(fn.enable_msi({0x0808'0040, 0x100}));
  EXPECT_EQ(function().get(0x54, 4), 0x0808'0040u);
  EXPECT_EQ(function().get(0x5C, 2), 0x100u);
  EXPECT_EQ(function().get(0x52, 2) & 0x71, 0x31u);
  EXPECT_EQ(got(fn.write(0x5C, 2, 0x4058)), passthrough_change::interrupts);
  EXPECT_EQ(got(fn.write(0x52, 2, 0)), passthrough_change::interrupts);
  EXPECT_FALSE(fn.guest_msi());
  ASSERT_TRUE(fn.disable_msi());
  EXPECT_EQ(function().get(0x52, 2) & 1, 0u);
}

TEST_F(PciPassthrough, TranslatesMsiX) {
  hypervisor::passthrough_function fn(config, (*devices)[0]);
  ASSERT_TRUE(fn.start());
  const test_cell<reloco::array<std::uint32_t, 0x2000>> bar0{};
  mmio_space_backend backend;
  RELOCO_UNSAFE("the array outlives the backend, and is as long as told") {
    backend = mmio_space_backend(bar0->data(), sizeof(*bar0));
  }
  io_space_ref<device_io_space> regs(backend);
  const auto info = fn.msix();
  ASSERT_TRUE(info);
  reloco::array<hypervisor::passthrough_vector, 5> vectors{};
  EXPECT_FALSE(hypervisor::passthrough_msix<>::try_create(regs, *info, vectors.as_span().first(4)));
  auto made = hypervisor::passthrough_msix<>::try_create(regs, *info, vectors.as_span());
  ASSERT_TRUE(made);
  auto &table = *made;
  EXPECT_EQ(table.trap_offset(), 0x3000u);
  EXPECT_EQ(table.trap_size(), 0x1000u);
  for (std::size_t i = 0; i < 5; ++i)
    EXPECT_EQ((*bar0)[0xC00 + i * 4 + 3], 1u); // masked

  EXPECT_FALSE(got(table.write(0x3010, 4, 0xFEE0'2000))); // still masked
  EXPECT_FALSE(got(table.write(0x3014, 4, 0)));
  EXPECT_FALSE(got(table.write(0x3018, 4, 0x66)));
  const auto changed = table.write(0x301C, 4, 0);
  ASSERT_TRUE(changed && *changed);
  EXPECT_EQ(**changed, 1);
  EXPECT_EQ(table.guest(1).message.address, 0xFEE0'2000u);
  EXPECT_EQ(table.guest(1).message.data, 0x66u);
  EXPECT_FALSE(table.guest(1).masked);
  EXPECT_EQ((*bar0)[0xC04], 0u); // the guest's address never reaches the function
  ASSERT_TRUE(table.set_host(1, {0x1'0808'0040, 0x101}));
  EXPECT_EQ((*bar0)[0xC04], 0x0808'0040u);
  EXPECT_EQ((*bar0)[0xC05], 1u);
  EXPECT_EQ((*bar0)[0xC06], 0x101u);
  EXPECT_EQ((*bar0)[0xC07], 0u);
  EXPECT_EQ(got(table.read(0x3010, 8)), 0xFEE0'2000u);
  EXPECT_EQ(got(table.read(0x3018, 8)), 0x66u);
  const auto both = table.write(0x3018, 8, 0x1'0000'0067); // data and mask at once
  ASSERT_TRUE(both && *both);
  EXPECT_TRUE(table.guest(1).masked);
  ASSERT_TRUE(table.mask_host(1));
  EXPECT_EQ((*bar0)[0xC07], 1u);
  EXPECT_EQ(table.read(0x3012, 2).error(), reloco::error::invalid_argument);

  // Registers on the same page are the function's own.
  ASSERT_TRUE(table.write(0x3050, 4, 0x1234'5678));
  EXPECT_EQ((*bar0)[0xC14], 0x1234'5678u);
  EXPECT_EQ(got(table.read(0x3052, 2)), 0x1234u);

  EXPECT_FALSE(fn.guest_msix());
  EXPECT_EQ(got(fn.write(0x72, 2, 0xC000)), passthrough_change::interrupts);
  EXPECT_FALSE(fn.guest_msix());
  EXPECT_EQ(got(fn.write(0x73, 1, 0x80)), passthrough_change::interrupts);
  EXPECT_TRUE(fn.guest_msix());
  EXPECT_EQ(get(fn, 0x72, 2), 0x8004u);
  ASSERT_TRUE(fn.set_msix(true));
  EXPECT_EQ(function().get(0x72, 2), 0x8004u);
  ASSERT_TRUE(fn.start());
  EXPECT_EQ(function().get(0x72, 2), 0x0004u);
  EXPECT_FALSE(fn.guest_msix());
}

TEST_F(PciPassthrough, ResetsTheFunction) {
  hypervisor::passthrough_function fn(config, (*devices)[0]);
  ASSERT_TRUE(fn.start());
  ASSERT_TRUE(fn.write(0x04, 2, 6));
  function().put(0x10, 0, 4); // as the reset does
  function().put(0x1C, 0, 4);
  const std::uint64_t before = env.time.get();
  ASSERT_TRUE(fn.reset(env));
  EXPECT_GE(env.time.get() - before, 100u);
  EXPECT_EQ(function().get(0x10, 4), (*devices)[0].bars[0].decoded.address);
  EXPECT_EQ(function().get(0x1C, 4), (*devices)[0].bars[2].decoded.address >> 32);
  EXPECT_EQ(get(fn, 0x04, 2), 0u);
  EXPECT_EQ(function().get(0x04, 2) & 0x0407, 0x0402u);
  function().put(0xA4, 0, 4);
  EXPECT_EQ(fn.reset(env).error(), reloco::error::unsupported_operation);
}

} // namespace
