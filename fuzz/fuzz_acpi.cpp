// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// ACPI tables: every kind that is read, each with whatever the input says is in it; and the Multiboot2 information of
// an x86 boot loader, which has the same shape.
//
// Input: one byte that picks the kind of table, then its contents behind the header, which is made here with the right
// size and checksum. For one kind the input is physical memory, where the tables have to be found first.
// Checks beyond "no crash": iterating ends.

#include "fuzz_common.hpp"

#include <structo/acpi/iommu.hpp>
#include <structo/acpi/madt.hpp>
#include <structo/acpi/platform.hpp>
#include <structo/acpi/tables.hpp>
#include <structo/acpi/topology.hpp>
#include <structo/arch/x86/multiboot2.hpp>

#include <vector>

namespace {

using namespace structo;
using reloco::span;
using reloco::string_view;
using structo_fuzz::check;
using bytes = std::vector<std::byte>;

constexpr std::uint64_t base = 0xE0000;

/** Physical memory with nothing else in it. */
struct memory {
  span<const std::byte> all;
  [[nodiscard]] reloco::result<span<const std::byte>> map(std::uint64_t address, std::size_t size) const noexcept {
    if (address < base || address - base > all.size() || size > all.size() - (address - base))
      return reloco::unexpected(reloco::error::out_of_range);
    return all.subspan(static_cast<std::size_t>(address - base), size);
  }
};

void put(bytes &b, std::size_t at, std::uint64_t v, std::size_t size) {
  for (std::size_t i = 0; i < size; ++i)
    b.at(at + i) = static_cast<std::byte>((v >> (8 * i)) & 0xFFU);
}
void sum_up(bytes &b, std::size_t from, std::size_t size, std::size_t where) {
  b.at(where) = std::byte{0};
  unsigned sum = 0;
  for (std::size_t i = 0; i < size; ++i)
    sum += std::to_integer<unsigned>(b.at(from + i));
  b.at(where) = static_cast<std::byte>((256U - (sum & 0xFFU)) & 0xFFU);
}

bytes make_table(string_view signature, span<const std::byte> body) {
  bytes b(acpi::table::header_size);
  for (std::size_t i = 0; i < 4; ++i)
    b.at(i) = static_cast<std::byte>(signature[i]);
  b.insert(b.end(), body.begin(), body.end());
  put(b, 4, b.size(), 4);
  put(b, 8, 3, 1);
  sum_up(b, 0, b.size(), 9);
  return b;
}

/** Walks to the end, and says how many there were. */
template <typename Entry> void each(acpi::entry_cursor c, std::size_t limit) {
  std::size_t n = 0;
  while (c.next<Entry>())
    check(++n <= limit, "every entry takes some of the table");
}

void read_table(const acpi::table &t) {
  using namespace acpi;
  const std::size_t limit = t.fields().size();
  structo_fuzz::touch(t.signature());
  structo_fuzz::touch(t.oem());
  structo_fuzz::touch(t.oem_table());
  if (const auto m = madt::from(t)) {
    const auto all = m->entries();
    each<cpu>(all, limit);
    each<io_apic>(all, limit);
    each<interrupt_override>(all, limit);
    each<local_nmi>(all, limit);
    each<gic_cpu>(all, limit);
    each<gic_distributor>(all, limit);
    each<gic_redistributor>(all, limit);
    each<gic_msi_frame>(all, limit);
    each<gic_its>(all, limit);
    (void)m->isa_interrupt(4);
    (void)m->local_apic();
  }
  if (const auto s = srat::from(t)) {
    each<memory_affinity>(s->entries(), limit);
    each<cpu_affinity>(s->entries(), limit);
    acpi::cpu c;
    c.uid = 3;
    (void)s->node_of(c);
  }
  if (const auto s = slit::from(t)) {
    for (std::uint32_t i = 0; i < 20; ++i)
      (void)s->distance(i, 19 - i);
    (void)s->distance(~0U, ~0U);
  }
  if (const auto p = pptt::from(t)) {
    for (std::uint32_t i = 0; i < 4; ++i) {
      (void)p->find(i);
      (void)p->find_cache(i, 1 + i);
    }
  }
  if (const auto d = dmar::from(t)) {
    (void)d->host_address_bits();
    auto units = d->entries();
    while (const auto u = units.next<vtd_unit>()) {
      auto scopes = u->devices;
      while (const auto s = scopes.next<device_scope>())
        (void)s->requester();
    }
    each<vtd_reserved_memory>(d->entries(), limit);
  }
  if (const auto i = iort::from(t)) {
    each<smmu_v3>(i->entries(), limit);
    for (const std::uint16_t requester : reloco::array<std::uint16_t, 4>{0, 8, 0x100, 0xFFFF}) {
      (void)i->smmu_of(0, requester);
      (void)i->its_of(0, requester);
    }
    (void)i->smmu_of("\\_SB_.MMC0", 1);
  }
  (void)fadt::from(t);
  if (const auto m = mcfg::from(t))
    for (std::size_t i = 0; i < m->size() && i < 300; ++i)
      (void)m->at(i).window_size();
  (void)hpet::from(t);
  (void)spcr::from(t);
  (void)tpm2_location::from(t);
  if (gtdt::from(t)) {
    each<gtdt::watchdog>(gtdt::devices(t), limit);
    auto blocks = gtdt::devices(t);
    while (const auto b = blocks.next<gtdt::timer_block>())
      for (std::size_t i = 0; i < b->size; ++i)
        (void)b->at(i);
  }
  if (const auto r = rhct::from(t))
    for (std::uint32_t uid = 0; uid < 3; ++uid)
      if (const auto h = r->find(uid))
        structo_fuzz::touch(h->isa);
}

void read_memory(span<const std::byte> body) {
  bytes ram(body.begin(), body.end());
  if (ram.size() < 36 + 36)
    return;
  // The first pointer is right, and what it leads to has the right sums; the rest is as it came.
  constexpr string_view name = "RSD PTR ";
  for (std::size_t i = 0; i < name.size(); ++i)
    ram.at(i) = static_cast<std::byte>(name[i]);
  sum_up(ram, 0, 20, 8);
  sum_up(ram, 0, 36, 32);
  const memory map{ram};
  const auto at = acpi::find_rsdp(ram, base);
  if (!at)
    return;
  const auto set = acpi::table_set<memory>::open(map, *at);
  if (!set)
    return;
  for (std::size_t i = 0; i < set->size() && i < 64; ++i)
    if (const auto t = set->at(i))
      read_table(*t);
  (void)set->find("APIC");
  (void)set->find("FACP", 1);
}

void read_multiboot(span<const std::byte> body) {
  using namespace arch::x86;
  bytes info(8);
  info.insert(info.end(), body.begin(), body.end());
  put(info, 0, info.size(), 4);
  auto reader = multiboot2_boot_info_reader::try_create(info);
  if (!reader)
    return;
  std::size_t tags = 0;
  for (const auto &tag : *reader) {
    check(++tags <= info.size() / 8 + 1, "every tag takes some of the information");
    if (!tag)
      break;
    structo_fuzz::touch(tag->payload);
    if (auto map = multiboot2_mmap_entries(*tag)) {
      std::size_t n = 0;
      for (const auto &e : *map) {
        check(++n <= info.size(), "the memory map ends");
        if (!e)
          break;
      }
    }
  }
}

void run(span<const std::byte> data) {
  structo_fuzz::input in(data);
  constexpr reloco::array<string_view, 14> kinds{"APIC", "SRAT", "SLIT", "PPTT", "DMAR", "IORT", "FACP",
                                                 "MCFG", "HPET", "SPCR", "TPM2", "GTDT", "RHCT", "SSDT"};
  const std::size_t pick = in.byte() % (kinds.size() + 2);
  if (pick == kinds.size()) {
    read_memory(in.rest());
  } else if (pick == kinds.size() + 1) {
    read_multiboot(in.rest());
  } else {
    const bytes b = make_table(kinds[pick], in.rest());
    const auto t = acpi::table::parse(b);
    check(t.has_value(), "a table with the right size and sum is one");
    read_table(*t);
  }
}

} // namespace

STRUCTO_FUZZ_TARGET(run)
