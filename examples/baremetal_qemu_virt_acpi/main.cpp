// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Reads the ACPI tables of the machine that run.sh describes to QEMU, and looks whether the hardware is where they say.

#include "fw_cfg.hpp"
#include "platform.hpp"
#include "traps.hpp"

#include <structo/acpi/iommu.hpp>
#include <structo/acpi/madt.hpp>
#include <structo/acpi/platform.hpp>
#include <structo/acpi/tables.hpp>
#include <structo/acpi/topology.hpp>

#include <reloco/array.hpp>

#include <cstdint>

namespace {

namespace acpi = structo::acpi;

int failures = 0;
void check(bool ok, const char *what) noexcept {
  rt::print(ok ? "  ok    " : "  FAIL  ");
  rt::print(what);
  rt::print("\n");
  failures += ok ? 0 : 1;
}
void say(const char *what, std::uint64_t value) noexcept {
  rt::print("        ");
  rt::print(what);
  rt::print(" ");
  rt::print_hex(static_cast<unsigned long>(value));
  rt::print("\n");
}
std::uint32_t read32(std::uint64_t at) noexcept {
  return *reinterpret_cast<volatile std::uint32_t *>(static_cast<std::uintptr_t>(at));
}

const acpi::identity_map memory;

reloco::result<std::uint64_t> rsdp() noexcept {
#if defined(__i386__) || defined(__x86_64__)
  RELOCO_ASSIGN_OR_RETURN(const auto bios, memory.map(0xE'0000, 0x2'0000));
  return acpi::find_rsdp(bios, 0xE'0000);
#else
  static reloco::array<std::byte, 0x8'0000> room{};
#if defined(__riscv)
  return fw_cfg::load_tables(fw_cfg::device(0x1010'0000), room);
#else
  return fw_cfg::load_tables(fw_cfg::device(0x0902'0000), room);
#endif
#endif
}

using table_set = acpi::table_set<acpi::identity_map>;

/** 4 CPUs in 2 sockets, each with half of the 256 MiB: the same for every architecture. */
void test_topology(const table_set &tables, const acpi::madt &madt) noexcept {
  std::size_t cpus = 0, right = 0;
  std::uint64_t memory_size = 0;
  const auto srat_table = tables.find("SRAT"), slit_table = tables.find("SLIT");
  check(srat_table && slit_table, "there are SRAT and SLIT");
  if (!srat_table || !slit_table)
    return;
  const auto srat = acpi::srat::from(*srat_table);
  const auto slit = acpi::slit::from(*slit_table);
  if (!srat || !slit)
    return check(false, "which can be read");
  auto all = madt.entries();
  while (const auto cpu = all.next<acpi::cpu>()) {
    right += cpu->enabled && srat->node_of(*cpu).value_or(9) == cpus / 2 ? 1 : 0;
    ++cpus;
  }
  check(!all.broken() && cpus == 4, "there are 4 CPUs");
  check(right == 4, "two in each node");
  auto ranges = srat->entries();
  bool both[2] = {false, false};
  while (const auto m = ranges.next<acpi::memory_affinity>()) {
    if (m->hot_pluggable || m->node > 1)
      continue;
    memory_size += m->size;
    both[m->node] = true;
  }
  say("memory", memory_size);
  check(both[0] && both[1] && memory_size > (250u << 20) && memory_size <= (256u << 20), "and half of the memory");
  check(slit->size() == 2 && slit->distance(0, 0) == 10 && slit->distance(0, 1) == 31 && slit->distance(1, 0) == 31,
        "which are 31 apart");
}

#if defined(__aarch64__) || defined(__arm__)
void test_pptt(const table_set &tables, const acpi::madt &madt) noexcept {
  const auto table = tables.find("PPTT");
  const auto pptt = table ? acpi::pptt::from(*table) : reloco::unexpected(table.error());
  if (!pptt)
    return check(false, "there is a PPTT");
  acpi::pptt::place of[4];
  std::size_t n = 0;
  auto all = madt.entries();
  while (const auto cpu = all.next<acpi::cpu>())
    if (const auto p = pptt->find(cpu->uid); p && n < 4)
      of[n++] = *p;
  check(n == 4 && of[0].package == of[1].package && of[2].package == of[3].package && of[0].package != of[2].package &&
            of[0].core != of[1].core && of[2].core != of[3].core,
        "two cores in each package");
}
#endif

/** Reads the host bridge through the window that MCFG says. */
void test_pci(const table_set &tables) noexcept {
  const auto table = tables.find("MCFG");
  const auto mcfg = table ? acpi::mcfg::from(*table) : reloco::unexpected(table.error());
  if (!mcfg || mcfg->size() != 1)
    return check(false, "there is one PCI segment");
  const auto pci = mcfg->at(0);
  say("PCI configuration space", pci.window());
  const std::uint32_t id = read32(pci.window());
  say("host bridge", id);
  check((id & 0xFFFF) == 0x8086 || (id & 0xFFFF) == 0x1B36, "PCI is where the MCFG says");
  check(pci.window_size() == (std::uint64_t{pci.last_bus} + 1) << 20 && pci.last_bus >= 15, "with all its buses");
}

#if defined(__i386__) || defined(__x86_64__)

void test_machine(const table_set &tables, const acpi::madt &madt) noexcept {
  check(madt.local_apic() == 0xFEE0'0000 && (read32(madt.local_apic() + 0x30) & 0xFF) >= 0x10, "the local APICs");
  check(madt.has_8259(), "and the 8259");
  auto chips = madt.entries();
  const auto chip = chips.next<acpi::io_apic>();
  check(chip && chip->first_interrupt == 0, "the I/O APIC");
  if (chip) {
    *reinterpret_cast<volatile std::uint32_t *>(static_cast<std::uintptr_t>(chip->address)) = 1; // the version
    check((read32(chip->address + 0x10) >> 16 & 0xFF) == 23, "with 24 pins");
  }
  const auto timer = madt.isa_interrupt(0), sci = madt.isa_interrupt(9), keyboard = madt.isa_interrupt(1);
  check(timer.interrupt == 2 && !timer.mode.level && sci.interrupt == 9 && sci.mode.level && !sci.mode.active_low &&
            keyboard.interrupt == 1 && !keyboard.mode.level,
        "the interrupts of the ISA bus");
  auto nmis = madt.entries();
  const auto nmi = nmis.next<acpi::local_nmi>();
  check(nmi && nmi->uid == acpi::local_nmi::all_cpus && nmi->lint == 1, "the NMI");

  const auto facp = tables.find("FACP");
  const auto fadt = facp ? acpi::fadt::from(*facp) : reloco::unexpected(facp.error());
  const auto dsdt = tables.load(fadt ? fadt->dsdt : 0);
  check(dsdt && dsdt->is("DSDT"), "the FADT has the address of the DSDT");
  if (!fadt)
    return;
  check(fadt->has_8042() && fadt->interrupt == 9 && !fadt->hardware_reduced(), "and what a PC has");
  check(fadt->can_reset() && fadt->reset_register.where == acpi::generic_address::space::port &&
            fadt->reset_register.address == 0xCF9 && fadt->reset_value == 0x0F,
        "and how to reset it");
  const auto port = static_cast<std::uint16_t>(fadt->pm_timer.address);
  std::uint32_t from, to;
  asm volatile("inl %1, %0" : "=a"(from) : "Nd"(port));
  for (volatile int i = 0; i < 100'000; i = i + 1) {
  }
  asm volatile("inl %1, %0" : "=a"(to) : "Nd"(port));
  check(fadt->pm_timer.where == acpi::generic_address::space::port && port != 0 && from != to, "its timer counts");

  const auto hpet_table = tables.find("HPET");
  const auto hpet = hpet_table ? acpi::hpet::from(*hpet_table) : reloco::unexpected(hpet_table.error());
  check(hpet && read32(hpet->registers.address) >> 16 == 0x8086, "the HPET");

  const auto dmar_table = tables.find("DMAR");
  const auto dmar = dmar_table ? acpi::dmar::from(*dmar_table) : reloco::unexpected(dmar_table.error());
  if (!dmar)
    return check(false, "there is a DMAR");
  check(dmar->host_address_bits() == 48 && dmar->can_remap_interrupts(), "the DMAR");
  auto units = dmar->entries();
  auto unit = units.next<acpi::vtd_unit>();
  check(unit && unit->address == 0xFED9'0000 && unit->size == 0x1000 && read32(unit->address) == 0x10, "a VT-d unit");
  if (!unit)
    return;
  bool chipset = false, interrupts = false;
  while (const auto scope = unit->devices.next<acpi::device_scope>()) {
    const auto id = scope->requester();
    chipset = chipset || (scope->type == acpi::device_scope::kind::device && id && *id == (0x1F << 3 | 2));
    interrupts =
        interrupts || (scope->type == acpi::device_scope::kind::io_apic && id && chip && scope->id == chip->id);
  }
  check(!unit->devices.broken() && chipset && interrupts, "which the disks and the I/O APIC are behind");
}

#elif defined(__riscv)

void test_machine(const table_set &tables, const acpi::madt &madt) noexcept {
  auto harts = madt.entries();
  const auto hart = harts.next<acpi::riscv_cpu>();
  const auto rhct_table = tables.find("RHCT");
  const auto rhct = rhct_table ? acpi::rhct::from(*rhct_table) : reloco::unexpected(rhct_table.error());
  if (!hart || !rhct)
    return check(false, "there is an RHCT");
  check(rhct->timebase_frequency() == 10'000'000, "the clock has 10 MHz");
  const auto can = rhct->find(hart->uid);
  if (!can)
    return check(false, "the hart is in the RHCT");
  rt::print("        ");
  for (const char c : can->isa) {
    const char text[2] = {c, '\0'};
    rt::print(text);
  }
  rt::print("\n");
  check(can->isa.starts_with(__riscv_xlen == 64 ? "rv64ima" : "rv32ima"), "the instruction set");
  check(__riscv_xlen == 32 || (can->address_bits >= 48 && can->cbom_block == 64 && can->cboz_block == 64),
        "the MMU and the cache instructions");

  const auto uart = tables.find("SPCR");
  const auto spcr = uart ? acpi::spcr::from(*uart) : reloco::unexpected(uart.error());
  check(spcr && spcr->registers.address == 0x1000'0000 &&
            (spcr->type == acpi::spcr::uart::ns16550 || spcr->type == acpi::spcr::uart::ns16550_gas),
        "the console");

  auto chips = madt.entries();
#if __riscv_xlen == 64
  const auto common = chips.next<acpi::imsic>();
  check(common && common->interrupts == 255 && common->hart_bits == 1, "the IMSICs");
  auto second = madt.entries();
  std::size_t n = 0;
  bool right = true;
  while (const auto chip = second.next<acpi::aplic>()) {
    ++n;
    right = right && chip->sources == 96 && chip->direct_harts == 0 && (read32(chip->address) >> 24) == 0x80;
  }
  check(n == 2 && right, "and an APLIC for each socket");
  check(hart->imsic != 0 && hart->imsic_size == 0x1000, "each hart has an interrupt file");
  const auto table = tables.find("RIMT");
  const auto rimt = table ? acpi::rimt::from(*table) : reloco::unexpected(table.error());
  const auto route = rimt ? rimt->iommu_of(0, 0x0108) : reloco::unexpected(rimt.error());
  check(route && route->id == 0x0108 && route->iommu.address != 0, "PCI devices are behind an IOMMU");
  if (route) {
    say("RISC-V IOMMU", route->iommu.address);
    check((read32(route->iommu.address) & 0xFF) == 0x10, "which is there");
  }
#else
  std::size_t n = 0;
  while (const auto chip = chips.next<acpi::plic>())
    n += chip->sources == 95 && chip->size == 0x60'0000 && read32(chip->address) == 0 ? 1 : 0;
  check(n == 2 && hart->imsic == 0, "a PLIC for each socket");
#endif
}

#else

void test_machine(const table_set &tables, const acpi::madt &madt) noexcept {
  auto chips = madt.entries();
  const auto chip = chips.next<acpi::gic_distributor>();
  check(chip && chip->address == 0x0800'0000 && read32(chip->address + 8) != 0, "the GIC's distributor");
  auto cpus = madt.entries();
  const auto cpu = cpus.next<acpi::gic_cpu>();
#if defined(__aarch64__)
  check(chip && chip->version == 3 && cpu && cpu->mpidr == 0, "is a GICv3");
  auto ranges = madt.entries();
  const auto range = ranges.next<acpi::gic_redistributor>();
  check(range && range->size >= 4 * 0x2'0000 && (read32(range->address + 0xFFE8) >> 4 & 0xF) == 3, "redistributors");
  auto translators = madt.entries();
  const auto its = translators.next<acpi::gic_its>();
  check(its.has_value(), "an ITS");
  const auto iort_table = tables.find("IORT");
  const auto iort = iort_table ? acpi::iort::from(*iort_table) : reloco::unexpected(iort_table.error());
  if (!iort || !its)
    return check(false, "there is an IORT");
  const auto stream = iort->smmu_of(0, 0x0008), device = iort->its_of(0, 0x0008);
  check(stream && stream->id == 0x0008 && read32(stream->address) != 0, "PCI devices are behind an SMMU");
  check(device && device->id == 0x0008 && device->its == its->id, "and send their MSIs to the ITS");
#else
  check(chip && chip->version == 2 && cpu && cpu->interface == 0x0801'0000 && read32(cpu->interface + 0xFC) != 0,
        "is a GICv2 with a CPU interface");
  auto frames = madt.entries();
  const auto frame = frames.next<acpi::gic_msi_frame>();
  check(frame && frame->count == 64 && frame->first == 80 && read32(frame->address + 8) == (80u << 16 | 64),
        "a frame for MSIs");
#endif
  const auto timers = tables.find("GTDT");
  const auto gtdt = timers ? acpi::gtdt::from(*timers) : reloco::unexpected(timers.error());
  check(gtdt && gtdt->virtual_.interrupt == 27 && gtdt->physical.interrupt == 30 &&
            gtdt->secure_physical.interrupt == 29 && gtdt->hypervisor.interrupt == 26 && gtdt->virtual_.mode.level,
        "the timers");
  const auto uart = tables.find("SPCR");
  const auto spcr = uart ? acpi::spcr::from(*uart) : reloco::unexpected(uart.error());
  check(spcr && spcr->registers.address == 0x0900'0000 && spcr->type == acpi::spcr::uart::pl011 &&
            spcr->has_interrupt && spcr->interrupt == 33,
        "the console");
  const auto facp = tables.find("FACP");
  const auto fadt = facp ? acpi::fadt::from(*facp) : reloco::unexpected(facp.error());
  check(fadt && fadt->hardware_reduced() && fadt->has_psci() && fadt->psci_by_hvc(), "PSCI");
}

#endif

void test() noexcept {
  const auto first = rsdp();
  if (!first)
    return check(false, "there is an RSDP");
  const auto tables = table_set::open(memory, *first);
  if (!tables)
    return check(false, "the RSDP leads to tables");
  bool good = true;
  for (std::size_t i = 0; i < tables->size(); ++i) {
    const auto t = tables->at(i);
    good = good && t.has_value();
    if (!t)
      continue;
    reloco::array<char, 5> name{};
    for (std::size_t n = 0; n < t->signature().size() && n < 4; ++n)
      name[n] = t->signature()[n];
    say(name.data(), t->bytes().size());
  }
  check(good && tables->size() >= 6, "all tables are good");
  const auto table = tables->find("APIC");
  const auto madt = table ? acpi::madt::from(*table) : reloco::unexpected(table.error());
  if (!madt)
    return check(false, "there is a MADT");
  test_topology(*tables, *madt);
#if defined(__aarch64__) || defined(__arm__)
  test_pptt(*tables, *madt);
#endif
  test_pci(*tables);
  test_machine(*tables, *madt);
}

} // namespace

extern "C" {
#if defined(__i386__) || defined(__x86_64__)
void kernel_main() {
#elif defined(__riscv)
void test_main(unsigned long) {
#else
void test_main() {
#endif
  test();
  rt::print(failures == 0 ? "passed\n" : "failed\n");
  platform::exit(failures == 0 ? 0 : 1);
}
} // extern "C"
