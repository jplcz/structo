// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// ACPI tables made here, with what QEMU's do not have (those are read by examples/baremetal_qemu_virt_acpi), and broken
// ones: whatever is in them, reading them ends and stays inside.

#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/acpi/iommu.hpp>
#include <structo/acpi/madt.hpp>
#include <structo/acpi/platform.hpp>
#include <structo/acpi/tables.hpp>
#include <structo/acpi/topology.hpp>

#include <reloco/int_ops.hpp>
#include <reloco/string_view.hpp>

#include <cstdint>
#include <initializer_list>
#include <vector>

using namespace structo;
using reloco::error;

namespace {

using bytes = std::vector<std::byte>;

/** Writes a table, or a part of one. */
struct RELOCO_OWNER maker {
  bytes b{};

  maker &put(std::uint64_t v, std::size_t n) RELOCO_LIFETIMEBOUND {
    for (; n > 0; --n, v >>= 8)
      b.push_back(static_cast<std::byte>(v & 0xFF));
    return *this;
  }
  maker &u8(std::uint64_t v) RELOCO_LIFETIMEBOUND { return put(v, 1); }
  maker &u16(std::uint64_t v) RELOCO_LIFETIMEBOUND { return put(v, 2); }
  maker &u32(std::uint64_t v) RELOCO_LIFETIMEBOUND { return put(v, 4); }
  maker &u64(std::uint64_t v) RELOCO_LIFETIMEBOUND { return put(v, 8); }
  maker &text(reloco::string_view s, std::size_t size) RELOCO_LIFETIMEBOUND {
    for (std::size_t i = 0; i < size; ++i)
      put(i < s.size() ? static_cast<unsigned char>(s[i]) : 0u, 1);
    return *this;
  }
  maker &zeros(std::size_t n) RELOCO_LIFETIMEBOUND {
    b.resize(reloco::checked_add<std::size_t>(b.size(), n).value());
    return *this;
  }
  maker &add(const maker &m) RELOCO_LIFETIMEBOUND {
    for (const std::byte v : m.b)
      b.push_back(v);
    return *this;
  }
  /** Changes what is there. */
  maker &set(std::size_t at, std::uint64_t v, std::size_t n) RELOCO_LIFETIMEBOUND {
    for (; n > 0; --n, ++at, v >>= 8)
      b.at(at) = static_cast<std::byte>(v & 0xFF);
    return *this;
  }
  maker &sum(std::size_t at, std::size_t size) RELOCO_LIFETIMEBOUND {
    b.at(at) = std::byte{0};
    unsigned s = 0;
    for (std::size_t i = 0; i < size; ++i)
      s += std::to_integer<unsigned>(b.at(i));
    return set(at, 0x100 - (s & 0xFF), 1);
  }
  maker &finish() RELOCO_LIFETIMEBOUND { return set(4, b.size(), 4).sum(9, b.size()); }
};
maker table(reloco::string_view signature, unsigned revision) {
  maker m;
  m.text(signature, 4).u32(0).u8(revision).u8(0).text("STRUCT", 6).text("TESTS", 8).zeros(12);
  return m;
}
/** An entry with an 8-bit type and size: what follows them. */
maker entry(unsigned type, const maker &rest) {
  maker m;
  return m.u8(type).u8(rest.b.size() + 2).add(rest);
}

/** Physical memory with the tables, from `base` on. */
struct ram {
  static constexpr std::uint64_t base = 0x7FE0'0000;
  bytes b{};

  std::uint64_t place(const maker &m) {
    b.resize((b.size() + 15) / 16 * 16);
    const std::uint64_t at = base + b.size();
    for (const std::byte v : m.b)
      b.push_back(v);
    return at;
  }
  reloco::result<reloco::span<const std::byte>> map(std::uint64_t address,
                                                    std::size_t size) const noexcept RELOCO_LIFETIMEBOUND {
    if (address < base || address - base > b.size() || b.size() - (address - base) < size)
      return reloco::unexpected(error::out_of_range);
    return reloco::span<const std::byte>(b).subspan(static_cast<std::size_t>(address - base), size);
  }
};

/** RSDP and root table; the RSDP is last. */
std::uint64_t root_of(ram &r, std::initializer_list<std::uint64_t> tables, bool old = false) {
  maker root = table(old ? "RSDT" : "XSDT", 1);
  for (const std::uint64_t t : tables)
    root.put(t, old ? 4 : 8);
  const std::uint64_t at = r.place(root.finish());
  maker rsdp;
  rsdp.text("RSD PTR ", 8).u8(0).text("STRUCT", 6).u8(old ? 0 : 2).u32(old ? at : 0).sum(8, 20);
  if (!old)
    rsdp.u32(36).u64(at).u32(0).sum(32, 36);
  return r.place(rsdp);
}

acpi::table parsed(const maker &m RELOCO_LIFETIMEBOUND) {
  auto t = acpi::table::parse(m.b);
  EXPECT_TRUE(t);
  return t.value();
}

maker x86_madt() {
  maker m = table("APIC", 4);
  m.u32(0xFEE0'0000).u32(1);
  m.add(entry(0, maker().u8(7).u8(4).u32(1)));                   // CPU 7, APIC ID 4
  m.add(entry(0, maker().u8(8).u8(0xFF).u32(0)));                // none
  m.add(entry(9, maker().u16(0).u32(300).u32(2).u32(9)));        // later
  m.add(entry(1, maker().u8(2).u8(0).u32(0xFEC0'0000).u32(0)));  // I/O APICs
  m.add(entry(1, maker().u8(3).u8(0).u32(0xFEC1'0000).u32(24))); //
  m.add(entry(2, maker().u8(0).u8(0).u32(2).u16(0)));            // the timer
  m.add(entry(2, maker().u8(0).u8(9).u32(9).u16(0xF)));          // level, active low
  m.add(entry(4, maker().u8(0xFF).u16(5).u8(1)));                // LINT1: NMI
  m.add(entry(0x0A, maker().u16(0xF).u32(9).u8(0).zeros(3)));    //
  m.add(entry(5, maker().u16(0).u64(0x1'FEE0'0000)));            // the local APICs are there
  m.add(entry(0x7F, maker().zeros(3)));                          // from the future
  return m.finish();
}

} // namespace

TEST(AcpiTables, AreFound) {
  for (const bool old : {false, true}) {
    ram r;
    const auto a = r.place(table("SSDT", 1).u32(1).finish()), b = r.place(table("SSDT", 1).u32(2).finish());
    const auto broken = r.place(table("HPET", 1).finish().set(20, 1, 1));
    const auto c = r.place(x86_madt());
    const auto rsdp = root_of(r, {a, broken, b, 0x1234, c}, old);
    const auto found = acpi::find_rsdp(reloco::span<const std::byte>(r.b).subspan(5), ram::base + 5);
    ASSERT_TRUE(found);
    EXPECT_EQ(*found, rsdp);
    const auto set = acpi::table_set<ram>::open(r, rsdp);
    ASSERT_TRUE(set);
    EXPECT_EQ(set->size(), 5u);
    EXPECT_TRUE(set->at(0));
    EXPECT_EQ(set->at(1).error(), error::io_error); // the checksum
    EXPECT_EQ(set->at(3).error(), error::out_of_range);
    EXPECT_EQ(set->at(5).error(), error::out_of_bounds);
    const auto second = set->find("SSDT", 1);
    ASSERT_TRUE(second);
    EXPECT_EQ(second->fields().u32(36), 2u);
    EXPECT_EQ(second->signature(), "SSDT");
    EXPECT_EQ(second->oem(), "STRUCT");
    EXPECT_EQ(second->oem_table(), "TESTS");
    EXPECT_EQ(set->find("SSDT", 2).error(), error::not_found);
    EXPECT_EQ(set->find("HPET").error(), error::io_error);
    EXPECT_TRUE(set->find("APIC"));
    EXPECT_EQ(acpi::table_set<ram>::open(r, a).error(), error::invalid_argument);
    EXPECT_FALSE(acpi::find_rsdp(reloco::span<const std::byte>(r.b).first(64), ram::base));
  }
  RELOCO_UNSAFE("only refused addresses are asked for") {
    const acpi::identity_map all;
    EXPECT_FALSE(all.map(0, 20));
    EXPECT_FALSE(all.map(~std::uintptr_t{0} - 5, 20));
  }
}

TEST(AcpiMadt, X86) {
  const maker m = x86_madt();
  const auto t = parsed(m);
  const auto madt = acpi::madt::from(t).value();
  auto all = madt.entries();
  EXPECT_EQ(all.count<acpi::cpu>(), 2u);
  const auto first = all.next<acpi::cpu>(), later = all.next<acpi::cpu>();
  ASSERT_TRUE(first && later);
  EXPECT_EQ(first->uid, 7u);
  EXPECT_EQ(first->hardware_id, 4u);
  EXPECT_TRUE(first->enabled);
  EXPECT_FALSE(first->can_be_enabled);
  EXPECT_EQ(later->uid, 9u);
  EXPECT_EQ(later->hardware_id, 300u);
  EXPECT_FALSE(later->enabled);
  EXPECT_TRUE(later->can_be_enabled);
  EXPECT_FALSE(all.next<acpi::cpu>());
  EXPECT_FALSE(all.broken());
  auto chips = madt.entries();
  (void)chips.next<acpi::io_apic>();
  const auto chip = chips.next<acpi::io_apic>();
  ASSERT_TRUE(chip);
  EXPECT_EQ(chip->id, 3u);
  EXPECT_EQ(chip->address, 0xFEC1'0000u);
  EXPECT_EQ(chip->first_interrupt, 24u);
  EXPECT_EQ(madt.isa_interrupt(0).interrupt, 2u);
  EXPECT_FALSE(madt.isa_interrupt(0).mode.level);
  EXPECT_TRUE(madt.isa_interrupt(9).mode.level && madt.isa_interrupt(9).mode.active_low);
  EXPECT_EQ(madt.isa_interrupt(4).interrupt, 4u);
  EXPECT_EQ(madt.local_apic(), 0x1'FEE0'0000u);
  EXPECT_TRUE(madt.has_8259());
  auto nmis = madt.entries();
  const auto one = nmis.next<acpi::local_nmi>(), two = nmis.next<acpi::local_nmi>();
  ASSERT_TRUE(one && two);
  EXPECT_EQ(one->uid, acpi::local_nmi::all_cpus);
  EXPECT_EQ(one->lint, 1u);
  EXPECT_EQ(two->uid, 9u);
  EXPECT_TRUE(two->mode.level);
  EXPECT_FALSE(acpi::srat::from(t)); // another table
}

TEST(AcpiMadt, ArmAndRiscv) {
  maker m = table("APIC", 5);
  m.zeros(8);
  m.add(entry(0x0B, maker()
                        .u16(0)
                        .u32(1)
                        .u32(5)
                        .u32(8)
                        .u32(0)
                        .u32(23)
                        .u64(0) // comes later
                        .u64(0x1000)
                        .u64(0x2000)
                        .u64(0x3000)
                        .u32(25)
                        .u64(0x4000)
                        .u64(0x101)
                        .u8(2)
                        .u8(0)
                        .u16(21)
                        .u16(0)));
  m.add(entry(0x0C, maker().u16(0).u32(0).u64(0x5000).u32(0).u8(4).zeros(3)));
  m.add(entry(0x0D, maker().u16(0).u32(6).u64(0x6000).u32(1).u16(32).u16(64)));
  m.add(entry(0x0D, maker().u16(0).u32(7).u64(0x7000).u32(0).u16(32).u16(64)));
  m.add(entry(0x0E, maker().u16(0).u64(0x8000).u32(0x4'0000)));
  m.add(entry(0x0F, maker().u16(0).u32(3).u64(0x9000).u32(0)));
  m.add(entry(0x18, maker().u8(1).u8(0).u32(1).u64(0x1'0000'0002).u32(11).u32(0x0300'0005).u64(0xA000).u32(0x1000)));
  m.add(entry(0x19, maker().u8(1).u8(0).u32(0).u16(255).u16(63).u8(1).u8(2).u8(3).u8(24)));
  m.add(entry(0x1A, maker().u8(1).u8(4).u32(0).u64(0).u16(2).u16(96).u32(100).u64(0xB000).u32(0x8000)));
  m.add(entry(0x1B, maker().u8(1).u8(5).u64(0).u16(95).u16(7).u32(0).u32(0x60'0000).u64(0xC000).u32(200)));
  m.finish();
  const auto t = parsed(m);
  const auto madt = acpi::madt::from(t).value();
  auto all = madt.entries();
  auto cpus = madt.entries();
  const auto arm = cpus.next<acpi::cpu>(), riscv = cpus.next<acpi::cpu>();
  ASSERT_TRUE(arm && riscv);
  EXPECT_EQ(arm->uid, 5u);
  EXPECT_EQ(arm->hardware_id, 0x101u);
  EXPECT_TRUE(!arm->enabled && arm->can_be_enabled);
  EXPECT_EQ(riscv->uid, 11u);
  EXPECT_EQ(riscv->hardware_id, 0x1'0000'0002u);
  const auto gic = all.next<acpi::gic_cpu>();
  ASSERT_TRUE(gic);
  EXPECT_EQ(gic->interface_number, 1u);
  EXPECT_EQ(gic->interface, 0x1000u);
  EXPECT_EQ(gic->virtual_cpu, 0x2000u);
  EXPECT_EQ(gic->hypervisor, 0x3000u);
  EXPECT_EQ(gic->redistributor, 0x4000u);
  EXPECT_EQ(gic->maintenance_interrupt, 25u);
  EXPECT_EQ(gic->performance_interrupt, 23u);
  EXPECT_EQ(gic->profiling_interrupt, 21u);
  EXPECT_EQ(gic->efficiency, 2u);
  const auto distributor = all.next<acpi::gic_distributor>();
  ASSERT_TRUE(distributor);
  EXPECT_EQ(distributor->address, 0x5000u);
  EXPECT_EQ(distributor->version, 4u);
  const auto frame = all.next<acpi::gic_msi_frame>(), asks = all.next<acpi::gic_msi_frame>();
  ASSERT_TRUE(frame && asks);
  EXPECT_TRUE(frame->id == 6 && frame->address == 0x6000 && frame->count == 32 && frame->first == 64);
  EXPECT_TRUE(asks->address == 0x7000 && asks->count == 0 && asks->first == 0);
  const auto range = all.next<acpi::gic_redistributor>();
  EXPECT_TRUE(range && range->address == 0x8000 && range->size == 0x4'0000);
  const auto its = all.next<acpi::gic_its>();
  EXPECT_TRUE(its && its->id == 3 && its->address == 0x9000);
  const auto hart = all.next<acpi::riscv_cpu>();
  EXPECT_TRUE(hart && hart->controller == 3 && hart->context == 5 && hart->imsic == 0xA000 &&
              hart->imsic_size == 0x1000);
  const auto files = all.next<acpi::imsic>();
  EXPECT_TRUE(files && files->interrupts == 255 && files->guest_interrupts == 63 && files->guest_bits == 1 &&
              files->hart_bits == 2 && files->group_bits == 3 && files->group_shift == 24);
  const auto aplic = all.next<acpi::aplic>();
  EXPECT_TRUE(aplic && aplic->id == 4 && aplic->direct_harts == 2 && aplic->sources == 96 &&
              aplic->first_interrupt == 100 && aplic->address == 0xB000 && aplic->size == 0x8000);
  const auto plic = all.next<acpi::plic>();
  EXPECT_TRUE(plic && plic->id == 5 && plic->sources == 95 && plic->max_priority == 7 && plic->size == 0x60'0000 &&
              plic->address == 0xC000 && plic->first_interrupt == 200);
}

TEST(AcpiTopology, NodesAndDistances) {
  maker m = table("SRAT", 3);
  m.zeros(12);
  m.add(entry(0, maker().u8(0x01).u8(4).u32(1).u8(0).u8(0x02).u8(0x03).u8(0x04).u32(0)));
  m.add(entry(2, maker().u16(0).u32(6).u32(300).u32(1).u32(0).u32(0)));
  m.add(entry(3, maker().u32(7).u32(5).u32(1).u32(0)));
  m.add(entry(7, maker().u16(0).u32(8).u32(11).u32(1).u32(0)));
  m.add(entry(2, maker().u16(0).u32(9).u32(301).u32(0).u32(0).u32(0))); // not in use
  m.add(entry(1, maker().u32(6).u16(0).u64(0x1'0000'0000).u64(0x8000'0000).u32(0).u32(3).u64(0)));
  m.add(entry(1, maker().u32(6).u16(0).u64(0).u64(0).u32(0).u32(0).u64(0))); // not in use
  m.finish();
  const auto t = parsed(m);
  const auto srat = acpi::srat::from(t).value();
  EXPECT_EQ(srat.node_of({0, 4, true, false}), 0x0403'0201u);
  EXPECT_EQ(srat.node_of({0, 300, true, false}), 6u);
  EXPECT_EQ(srat.node_of({5, 0x101, true, false}), 7u);
  EXPECT_EQ(srat.node_of({11, 2, true, false}), 8u);
  EXPECT_FALSE(srat.node_of({0, 301, true, false}));
  auto all = srat.entries();
  EXPECT_EQ(all.count<acpi::memory_affinity>(), 1u);
  const auto memory = all.next<acpi::memory_affinity>();
  EXPECT_TRUE(memory && memory->node == 6 && memory->base == 0x1'0000'0000 && memory->size == 0x8000'0000 &&
              memory->hot_pluggable && !memory->persistent);

  maker d = table("SLIT", 1);
  d.u64(2).u8(10).u8(21).u8(22).u8(10).finish();
  const auto dt = parsed(d);
  const auto slit = acpi::slit::from(dt).value();
  EXPECT_EQ(slit.distance(0, 1), 21u);
  EXPECT_EQ(slit.distance(1, 0), 22u);
  EXPECT_EQ(slit.distance(2, 2), 10u);
  EXPECT_EQ(slit.distance(0, 2), 20u);
  d.set(36, 3, 8).finish();
  EXPECT_FALSE(acpi::slit::from(parsed(d)));
}

TEST(AcpiTopology, CoresAndCaches) {
  maker m = table("PPTT", 2);
  const auto cpu = [](maker &to, unsigned flags, std::size_t parent, unsigned uid,
                      std::initializer_list<std::size_t> caches) {
    const std::size_t at = to.b.size();
    maker e;
    e.u16(0).u32(flags).u32(parent).u32(uid).u32(caches.size());
    for (const std::size_t c : caches)
      e.u32(c);
    to.add(entry(0, e));
    return at;
  };
  const auto cache = [](maker &to, std::size_t next, std::uint32_t size, unsigned kind) {
    const std::size_t at = to.b.size();
    to.add(entry(1, maker().u16(0).u32(0x7F).u32(next).u32(size).u32(64).u8(8).u8(kind << 2).u16(64)));
    return at;
  };
  const std::size_t l3 = cache(m, 0, 32u << 20, 3);
  const std::size_t package = cpu(m, 1 | 2, 0, 0, {l3}); // It has a number too, the one of the first CPU.
  const std::size_t cluster = cpu(m, 0, package, 0, {});
  const std::size_t l2 = cache(m, 0, 1u << 20, 2), l1i = cache(m, l2, 48u << 10, 1), l1d = cache(m, l2, 32u << 10, 0);
  const std::size_t core = cpu(m, 0, cluster, 0, {l1i, l1d});
  (void)cpu(m, 2 | 4 | 8, core, 0, {});
  (void)cpu(m, 2 | 4 | 8, core, 1, {});
  (void)cpu(m, 2 | 8, cluster, 2, {});
  const std::size_t itself = m.b.size();
  (void)cpu(m, 2 | 8, itself, 3, {});
  m.finish();
  const auto t = parsed(m);
  const auto pptt = acpi::pptt::from(t).value();
  const auto a = pptt.find(0).value(), b = pptt.find(1).value(), c = pptt.find(2).value();
  EXPECT_TRUE(a.core == b.core && a.cluster == b.cluster && a.package == b.package);
  EXPECT_TRUE(a.core != c.core && a.cluster == c.cluster && a.package == c.package);
  EXPECT_EQ(a.core, core);
  EXPECT_EQ(a.cluster, cluster);
  EXPECT_EQ(a.package, package);
  EXPECT_EQ(pptt.find(3).error(), error::io_error);
  EXPECT_EQ(pptt.find(4).error(), error::not_found);
  EXPECT_EQ(pptt.find_cache(1, 1).value().size, 32u << 10);
  EXPECT_EQ(pptt.find_cache(1, 1, true).value().size, 48u << 10);
  const auto second = pptt.find_cache(0, 2).value();
  EXPECT_TRUE(second.id == l2 && second.data && second.instructions && second.ways == 8 && second.line_size == 64 &&
              second.sets == 64);
  EXPECT_EQ(pptt.find_cache(0, 3).value().id, l3);
  EXPECT_EQ(pptt.find_cache(2, 1).value().id, l3); // it has no other
  EXPECT_EQ(pptt.find_cache(0, 4).error(), error::not_found);
}

TEST(AcpiPlatform, WhatAMachineHas) {
  maker f = table("FACP", 6);
  f.zeros(276 - 36);
  f.set(40, 0x1000, 4).set(45, 4, 1).set(46, 9, 2).set(76, 0x608, 4).set(109, 2, 2).set(112, 1u << 10 | 1u << 8, 4);
  f.set(116, 1, 1).set(117, 8, 1).set(119, 1, 1).set(120, 0xCF9, 8).set(128, 6, 1).set(129, 3, 2);
  f.finish();
  auto fadt = acpi::fadt::from(parsed(f)).value();
  EXPECT_TRUE(fadt.profile == 4 && fadt.interrupt == 9 && fadt.dsdt == 0x1000 && fadt.has_8042() && fadt.can_reset() &&
              fadt.reset_value == 6 && fadt.reset_register.address == 0xCF9);
  EXPECT_TRUE(fadt.pm_timer.address == 0x608 && fadt.pm_timer.where == acpi::generic_address::space::port &&
              fadt.pm_timer_has_32_bits() && fadt.has_psci() && fadt.psci_by_hvc());
  f.set(140, 0x2'0000'0000, 8).finish();
  EXPECT_EQ(acpi::fadt::from(parsed(f)).value().dsdt, 0x2'0000'0000u);
  maker ancient = table("FACP", 1);
  ancient.zeros(116 - 36).set(40, 0x3000, 4).finish();
  fadt = acpi::fadt::from(parsed(ancient)).value();
  EXPECT_TRUE(fadt.dsdt == 0x3000 && !fadt.can_reset() && !fadt.pm_timer);

  maker g = table("MCFG", 1);
  g.zeros(8).u64(0xE000'0000).u16(0).u8(0).u8(0xFF).u32(0).u64(0x40'0000'0000).u16(1).u8(0x20).u8(0x3F).u32(0);
  g.u32(0).finish(); // some bytes that are no entry
  const auto gt = parsed(g);
  const auto mcfg = acpi::mcfg::from(gt).value();
  ASSERT_EQ(mcfg.size(), 2u);
  EXPECT_EQ(mcfg.at(0).window_size(), 256u << 20);
  EXPECT_EQ(mcfg.at(1).segment, 1u);
  EXPECT_EQ(mcfg.at(1).window(), 0x40'0200'0000u);
  EXPECT_EQ(mcfg.at(1).window_size(), 32u << 20);
  EXPECT_EQ(mcfg.at(2).window(), 0u);

  maker c = table("SPCR", 4);
  c.u8(0x12).zeros(3).u8(0).u8(32).u8(0).u8(3).u64(0x1000'0000).u8(8).u8(0).u32(33).u8(7).zeros(17).u32(48'000'000);
  c.u32(1'500'000).finish();
  auto spcr = acpi::spcr::from(parsed(c)).value();
  EXPECT_TRUE(spcr.type == acpi::spcr::uart::ns16550_gas && spcr.registers.bits == 32 && spcr.registers.access == 3 &&
              spcr.registers.address == 0x1000'0000 && spcr.has_interrupt && spcr.interrupt == 33);
  EXPECT_EQ(spcr.clock_frequency, 48'000'000u);
  EXPECT_EQ(spcr.baud_rate, 1'500'000u);
  c.set(8, 2, 1).finish();
  spcr = acpi::spcr::from(parsed(c)).value();
  EXPECT_TRUE(spcr.baud_rate == 115'200 && spcr.clock_frequency == 0);

  maker p = table("TPM2", 4);
  p.u16(0).u16(0).u64(0xFED4'0040).u32(7).zeros(12).u32(0x1'0000).u64(0x7F00'0000).finish();
  const auto tpm = acpi::tpm2_location::from(parsed(p)).value();
  EXPECT_TRUE(tpm.start == acpi::tpm2_location::interface::crb && tpm.control == 0xFED4'0040 &&
              tpm.log == 0x7F00'0000 && tpm.log_size == 0x1'0000);

  maker h = table("HPET", 1);
  h.u32(0).u8(0).zeros(3).u64(0xFED0'0000).u8(1).u16(100).u8(0).finish();
  const auto hpet = acpi::hpet::from(parsed(h)).value();
  EXPECT_TRUE(hpet.registers.address == 0xFED0'0000 && hpet.number == 1 && hpet.minimum_tick == 100);
}

TEST(AcpiPlatform, TimersOfArmCpus) {
  maker m = table("GTDT", 3);
  m.u64(0).u32(0).u32(29).u32(0).u32(30).u32(2).u32(27).u32(4).u32(26).u32(1).u64(0).u32(2).u32(104).u32(28).u32(0);
  maker block;
  block.u8(0).u16(20 + 2 * 40).u8(0).u64(0x2A81'0000).u32(3).u32(20); // It says 3 and has 2.
  for (unsigned i = 0; i < 2; ++i)
    block.u8(i).zeros(3).u64(0x2A82'0000 + i * 0x1'0000).u64(0).u32(90 + i).u32(0).u32(0).u32(0).u32(i | 2);
  m.add(block);
  m.u8(1).u16(28).u8(0).u64(0x2A44'0000).u64(0x2A45'0000).u32(93).u32(4);
  m.finish();
  const auto t = parsed(m);
  const auto g = acpi::gtdt::from(t).value();
  EXPECT_TRUE(g.secure_physical.interrupt == 29 && g.secure_physical.mode.level && !g.secure_physical.mode.active_low);
  EXPECT_TRUE(g.physical.interrupt == 30 && g.physical.mode.active_low);
  EXPECT_TRUE(g.virtual_.interrupt == 27 && g.virtual_.always_on);
  EXPECT_TRUE(g.hypervisor.interrupt == 26 && !g.hypervisor.mode.level);
  EXPECT_EQ(g.hypervisor_virtual.interrupt, 28u);
  auto devices = acpi::gtdt::devices(t);
  const auto timers = devices.next<acpi::gtdt::timer_block>();
  ASSERT_TRUE(timers);
  EXPECT_EQ(timers->address, 0x2A81'0000u);
  ASSERT_EQ(timers->size, 2u);
  const auto second = timers->at(1);
  EXPECT_TRUE(second.number == 1 && second.address == 0x2A83'0000 && second.physical.interrupt == 91 && second.secure &&
              second.physical.always_on);
  EXPECT_EQ(timers->at(2).address, 0u);
  const auto dog = devices.next<acpi::gtdt::watchdog>();
  EXPECT_TRUE(dog && dog->refresh == 0x2A44'0000 && dog->control == 0x2A45'0000 && dog->interrupt.interrupt == 93 &&
              dog->secure);
}

TEST(AcpiPlatform, WhatHartsCanDo) {
  maker m = table("RHCT", 1);
  m.u32(0).u64(10'000'000).u32(5).u32(56);
  m.u16(0).u16(8 + 10).u16(1).u16(9).text("rv64imafd", 10); // at 56
  m.u16(1).u16(10).u16(1).u8(0).u8(6).u8(0).u8(7);          // at 74
  m.u16(2).u16(8).u16(1).u8(0).u8(1);                       // at 84
  m.u16(0xFFFF).u16(24).u16(1).u16(3).u32(4).u32(56).u32(74).u32(84);
  m.u16(0xFFFF).u16(20).u16(1).u16(9).u32(5).u32(56).u32(0xFFFF'FFF0); // more than it has, and somewhere else
  m.finish();
  const auto t = parsed(m);
  const auto rhct = acpi::rhct::from(t).value();
  EXPECT_EQ(rhct.timebase_frequency(), 10'000'000u);
  const auto h = rhct.find(4).value();
  EXPECT_EQ(h.isa, "rv64imafd");
  EXPECT_TRUE(h.cbom_block == 64 && h.cbop_block == 0 && h.cboz_block == 128 && h.address_bits == 48);
  EXPECT_EQ(rhct.find(5).value().isa, "rv64imafd");
  EXPECT_EQ(rhct.find(6).error(), error::not_found);
}

namespace {

maker arm_iort() {
  maker m = table("IORT", 3);
  m.u32(4).u32(48).u32(0);
  const auto map = [](unsigned first, unsigned count, unsigned to, std::size_t node, unsigned flags = 0) {
    return maker().u32(first).u32(count - 1).u32(to).u32(node).u32(flags);
  };
  m.u8(0).u16(24).u8(1).u32(0).u32(0).u32(0).u32(1).u32(7); // at 48: the ITS with the number 7
  // At 72: an SMMU, 68 bytes and two mappings. The first is for its own MSIs.
  m.u8(4).u16(68 + 40).u8(4).u32(1).u32(2).u32(68).u64(0x2B40'0000).u32(1).u32(0).u64(0).u32(0);
  m.u32(74).u32(75).u32(77).u32(79).u32(0).u32(0);
  m.add(map(0, 1, 0xFFFF, 48, 1)).add(map(0, 0x1'0000, 0x10'0000, 48));
  // At 180: PCI segment 2. Bus 0 is behind the SMMU, the others are not.
  m.u8(2).u16(36 + 40).u8(3).u32(2).u32(2).u32(36).u64(0).u32(0).u32(2).u8(48).zeros(3);
  m.add(map(0, 0x100, 0x5000, 72)).add(map(0x100, 0xFF00, 0x100, 48));
  // At 256: something that is not on a bus.
  m.u8(1)
      .u16(44 + 20)
      .u8(4)
      .u32(3)
      .u32(1)
      .u32(44)
      .u32(0)
      .u64(0)
      .u8(40)
      .text("\\_SB_.MMC0", 15)
      .add(map(0, 1, 0x77, 72, 1));
  return m.finish();
}
maker riscv_rimt() {
  maker m = table("RIMT", 1);
  m.u32(4).u32(48).u32(0);
  m.u8(0).u8(1).u16(40).u16(0).u16(0).text("RSCV0004", 8).u64(0x301'0000).u32(0).u32(0).u16(0).u16(0).u16(0).u16(40);
  m.u8(0).u8(1).u16(40).u16(0).u16(1).text("", 8).u64(0).u32(1).u32(0).u16(0).u16(0x0010).u16(0).u16(40); // at 88
  m.u8(1).u8(1).u16(60).u16(0).u16(2).u32(0).u16(0).u16(0).u16(20).u16(2);                                // at 128
  m.u32(0).u32(0x10).u32(0).u32(48).u32(0).u32(0x10).u32(0xFFF0).u32(0x1'0010).u32(88).u32(0);
  m.u8(2).u8(1).u16(44).u16(0).u16(3).u16(24).u16(1).text("\\_SB_.DMA0", 12).u32(0).u32(4).u32(0x20).u32(48).u32(0);
  return m.finish();
}
maker intel_dmar() {
  maker m = table("DMAR", 1);
  m.u8(38).u8(3).zeros(10);
  m.u16(0).u16(16 + 8).u8(0).u8(0).u16(0).u64(0xFED9'0000).u8(1).u8(8).u16(0).u8(0).u8(0).u8(2).u8(0); // the GPU's
  m.u16(0).u16(16 + 8 + 10).u8(1).u8(1).u16(0).u64(0xFED9'1000);
  m.u8(3).u8(8).u16(0).u8(2).u8(0xF0).u8(0x1F).u8(0);
  m.u8(2).u8(10).u16(0).u8(0).u8(0).u8(0x1C).u8(4).u8(0).u8(0); // behind a bridge
  m.u16(1).u16(24 + 8).u16(0).u16(0).u64(0x7B80'0000).u64(0x7FFF'FFFF).u8(1).u8(8).u16(0).u8(0).u8(0).u8(2).u8(0);
  return m.finish();
}

} // namespace

TEST(AcpiIommu, Arm) {
  const maker m = arm_iort();
  const auto t = parsed(m);
  const auto iort = acpi::iort::from(t).value();
  auto all = iort.entries();
  const auto smmu = all.next<acpi::smmu_v3>();
  EXPECT_TRUE(smmu && smmu->address == 0x2B40'0000 && smmu->coherent && smmu->event_interrupt == 74 &&
              smmu->request_interrupt == 75 && smmu->error_interrupt == 77 && smmu->sync_interrupt == 79);
  EXPECT_FALSE(all.broken());
  const auto stream = iort.smmu_of(2, 0x08).value();
  EXPECT_TRUE(stream.address == 0x2B40'0000 && stream.id == 0x5008);
  const auto msi = iort.its_of(2, 0x08).value();
  EXPECT_TRUE(msi.its == 7 && msi.id == 0x10'5008);
  EXPECT_EQ(iort.smmu_of(2, 0x100).error(), error::not_found);
  EXPECT_EQ(iort.its_of(2, 0x108).value().id, 0x108u);
  EXPECT_EQ(iort.its_of(1, 0x108).error(), error::not_found); // no such segment
  EXPECT_EQ(iort.smmu_of("\\_SB_.MMC0").value().id, 0x77u);
  EXPECT_EQ(iort.its_of("\\_SB_.MMC0").value().id, 0x10'0077u);
  EXPECT_FALSE(iort.smmu_of("\\_SB_.MMC1"));
}

TEST(AcpiIommu, RiscV) {
  const maker m = riscv_rimt();
  const auto t = parsed(m);
  const auto rimt = acpi::rimt::from(t).value();
  EXPECT_EQ(rimt.entries().count<acpi::riscv_iommu_location>(), 2u);
  const auto first = rimt.iommu_of(0, 0x0F).value();
  EXPECT_TRUE(first.iommu.address == 0x301'0000 && first.id == 0x0F);
  const auto other = rimt.iommu_of(0, 0x10).value();
  EXPECT_TRUE(other.iommu.address == 0 && other.iommu.requester == 0x10 && other.id == 0x1'0010);
  EXPECT_EQ(rimt.iommu_of(1, 0).error(), error::not_found);
  EXPECT_EQ(rimt.iommu_of("\\_SB_.DMA0", 3).value().id, 0x23u);
  EXPECT_FALSE(rimt.iommu_of("\\_SB_.DMA0", 4));
}

TEST(AcpiIommu, Intel) {
  const maker m = intel_dmar();
  const auto t = parsed(m);
  const auto dmar = acpi::dmar::from(t).value();
  EXPECT_EQ(dmar.host_address_bits(), 39u);
  EXPECT_TRUE(dmar.can_remap_interrupts() && dmar.must_not_use_x2apic());
  auto all = dmar.entries();
  auto gpu = all.next<acpi::vtd_unit>(), rest = all.next<acpi::vtd_unit>();
  ASSERT_TRUE(gpu && rest);
  EXPECT_TRUE(gpu->address == 0xFED9'0000 && !gpu->all_others && gpu->size == 0x1000);
  EXPECT_EQ(gpu->devices.next<acpi::device_scope>()->requester(), 0x10);
  EXPECT_FALSE(gpu->devices.next<acpi::device_scope>());
  EXPECT_TRUE(rest->all_others && rest->size == 0x2000);
  const auto chip = rest->devices.next<acpi::device_scope>(), bridge = rest->devices.next<acpi::device_scope>();
  ASSERT_TRUE(chip && bridge);
  EXPECT_TRUE(chip->type == acpi::device_scope::kind::io_apic && chip->id == 2 && chip->requester() == 0xF0F8);
  EXPECT_TRUE(bridge->type == acpi::device_scope::kind::bridge && bridge->path.size() == 4 && !bridge->requester());
  auto reserved = dmar.entries();
  auto memory = reserved.next<acpi::vtd_reserved_memory>();
  ASSERT_TRUE(memory);
  EXPECT_TRUE(memory->base == 0x7B80'0000 && memory->last == 0x7FFF'FFFF &&
              memory->devices.next<acpi::device_scope>()->requester() == 0x10);
}

namespace {

/** Reads all there is in a table, whichever it says it is. */
std::uint64_t read_all(const acpi::table &t) {
  std::uint64_t seen = 0;
  if (const auto madt = acpi::madt::from(t)) {
    auto e = madt->entries();
    seen += e.count<acpi::cpu>() + e.count<acpi::gic_cpu>() + madt->local_apic() + madt->isa_interrupt(9).interrupt;
  }
  if (const auto srat = acpi::srat::from(t))
    seen += srat->node_of({1, 1, true, false}).value_or(0) + srat->entries().count<acpi::memory_affinity>();
  if (const auto slit = acpi::slit::from(t))
    seen += slit->distance(1, 1);
  if (const auto pptt = acpi::pptt::from(t))
    for (unsigned uid = 0; uid < 4; ++uid)
      seen += (pptt->find(uid) ? 1u : 0u) + (pptt->find_cache(uid, 2) ? 1u : 0u) + (pptt->find_cache(uid, 9) ? 1u : 0u);
  if (const auto rhct = acpi::rhct::from(t))
    seen += rhct->find(4) ? 1u : 0u;
  if (const auto iort = acpi::iort::from(t))
    seen += (iort->smmu_of(2, 8) ? 1u : 0u) + (iort->its_of(2, 8) ? 1u : 0u) + (iort->its_of("\\_SB_.MMC0") ? 1u : 0u);
  if (const auto rimt = acpi::rimt::from(t))
    seen += (rimt->iommu_of(0, 0x10) ? 1u : 0u) + (rimt->iommu_of("\\_SB_.DMA0") ? 1u : 0u);
  if (const auto dmar = acpi::dmar::from(t)) {
    auto e = dmar->entries();
    while (auto unit = e.next<acpi::vtd_unit>())
      while (const auto scope = unit->devices.next<acpi::device_scope>())
        seen += scope->requester().value_or(0);
  }
  auto devices = acpi::gtdt::devices(t);
  while (const auto block = devices.next<acpi::gtdt::timer_block>())
    for (std::size_t i = 0; i < block->size; ++i)
      seen += block->at(i).address;
  return seen;
}

} // namespace

TEST(AcpiTables, BrokenOnesDoNoHarm) {
  std::vector<maker> all{x86_madt(), arm_iort(), riscv_rimt(), intel_dmar()};
  maker p = table("PPTT", 2);
  p.add(entry(0, maker().u16(0).u32(1).u32(0).u32(0).u32(1).u32(60)));
  p.add(entry(1, maker().u16(0).u32(0x7F).u32(0).u32(1024).u32(64).u8(8).u8(0).u16(64)));
  p.add(entry(0, maker().u16(0).u32(10).u32(36).u32(1).u32(1).u32(60)));
  all.push_back(p.finish());
  std::uint64_t seen = 0;
  for (const maker &good : all) {
    EXPECT_NE(read_all(parsed(good)), 0u);
    for (std::size_t at = 10; at < good.b.size(); ++at)
      for (const unsigned v : {0x00u, 0x01u, 0x24u, 0x7Fu, 0xFFu}) {
        maker bad = good;
        bad.set(at, v, 1).finish();
        seen += read_all(parsed(bad));
      }
    for (std::size_t size = 36; size < good.b.size(); ++size) {
      maker bad = good;
      bad.b.resize(size);
      seen += read_all(parsed(bad.finish()));
    }
  }
  EXPECT_NE(seen, 0u);
}
