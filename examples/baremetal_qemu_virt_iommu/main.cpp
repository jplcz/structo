// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The IOMMU drivers on QEMU: two `edu` devices (docs/specs/edu.rst in QEMU), whose DMA engine copies between memory and
// a buffer of theirs, reach what is mapped for them and nothing else.

#include "board.hpp"

#include <structo/arch/page_table_memory.hpp>
#include <structo/dma_region.hpp>
#include <structo/hypervisor/pci_passthrough.hpp>
#include <structo/iommu/iommu.hpp>
#include <structo/iommu/page_table.hpp>
#include <structo/pci/enumerate.hpp>
#include <structo/pci/function.hpp>

#include <reloco/array.hpp>
#include <reloco/external_vector.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

extern "C" {
void trap(unsigned long kind, void *frame);
void kernel_main();
void second_main() {}
bool probe_copy(void *to, const void *from, unsigned long n);
void probe_failed();
}

namespace {

using namespace structo;
using iommu::access;
using iommu::fault_reason;
using reg32 = io_address<std::uint32_t, device_io_space>;
using reg64 = io_address<std::uint64_t, device_io_space>;

int failures = 0;
constexpr bool verbose = false; ///< Print all faults.
bool check(bool ok, const char *what) {
  rt::print(ok ? "  ok    " : "  FAIL  ");
  rt::print(what);
  rt::print("\n");
  failures += ok ? 0 : 1;
  return ok;
}

constexpr std::size_t words_per_page = 1024;
struct alignas(4096) page {
  reloco::array<std::uint32_t, words_per_page> words;
};
page pages[4];
alignas(0x20'0000) page large[512];
struct alignas(4096) driver_memory {
  reloco::array<std::uint8_t, board::driver::dma_bytes(8)> bytes;
};
driver_memory memory;
struct alignas(16384) table_memory {
  reloco::array<std::uint64_t, 512 * 32> words;
};
table_memory table_words;
reloco::array<pci::device, 16> device_records;
volatile std::uint32_t interrupts[256];

template <typename T> std::uint64_t phys(const T &object) { return reinterpret_cast<std::uintptr_t>(&object); }

using phys_type = phys_addr<void, host_phys_space>;
using arena = arch::table_arena<phys_type>;

/** One `edu` device. */
struct edu {
  pci::address where;
  mmio_space_backend window;
  io_space_ref<device_io_space> regs{window};

  explicit edu(const pci::device &d) : where(d.where), window(board::map(d.bars[0].cpu_address, 0x10'0000)) {}

  std::uint32_t id() const { return where.requester_id(); }

  bool copy(std::uint64_t from, std::uint64_t to, std::uint32_t command) const {
    put(0x80, from);
    put(0x88, to);
    put(0x90, 64);
    (void)regs.write(reg32{0x98}, command | 1);
    const std::uint64_t start = board::now_ms();
    while (board::now_ms() - start < 2000) {
      const auto busy = regs.read(reg32{0x98});
      if (busy && (*busy & 1) == 0)
        return true;
    }
    return false;
  }
  void put(std::uint64_t at, std::uint64_t v) const {
    // In halves, as 32-bit CPUs do.
    if constexpr (sizeof(void *) == 8) {
      (void)regs.write(reg64{at}, v);
    } else {
      (void)regs.write(reg32{at}, static_cast<std::uint32_t>(v));
      (void)regs.write(reg32{at + 4}, static_cast<std::uint32_t>(v >> 32));
    }
  }
  /** Copies 64 bytes at the device's address @p from to @p to, through its buffer. */
  bool move(std::uint64_t from, std::uint64_t to) const { return copy(from, 0x4'0000, 0) && copy(0x4'0000, to, 2); }
};

void fill(page &p, std::uint32_t with) {
  for (std::size_t i = 0; i < 16; ++i)
    *const_cast<volatile std::uint32_t *>(&p.words[i]) = with == 0 ? 0 : with + static_cast<std::uint32_t>(i);
}
bool holds(const page &p, std::uint32_t value) {
  board::env().barrier();
  for (std::size_t i = 0; i < 16; ++i)
    if (*const_cast<const volatile std::uint32_t *>(&p.words[i]) != (value == 0 ? 0 : value + i))
      return false;
  return true;
}

/** Fetches all faults; the first is @p expected, if there has to be one. */
bool faulted(board::driver &unit, std::uint32_t device, fault_reason reason, std::uint64_t address) {
  bool found = false;
  for (;;) {
    const auto f = unit.poll_fault();
    if (!f)
      return false;
    if (!*f)
      return found;
    if (verbose) {
      rt::print("        fault, device ");
      rt::print_hex((*f)->device);
      rt::print(" code ");
      rt::print_hex((*f)->code);
      rt::print(" address ");
      rt::print_hex(static_cast<unsigned long>((*f)->address.value_or(0) >> 12));
      rt::print("\n");
    }
    const bool same_page =
        reason == fault_reason::device_blocked || !(*f)->address || ((*(*f)->address ^ address) >> 12) == 0;
    if ((*f)->device == device && same_page &&
        ((*f)->reason == reason || ((*f)->reason != fault_reason::device_blocked && reason == fault_reason::other)))
      found = true;
  }
}

// Above 4 GiB where the CPU can tell an edu device such an address, which takes a 64-bit store.
constexpr std::uint64_t iova = sizeof(void *) == 8 ? 0x9'0000'0000 : 0x9000'0000;

#if defined(__riscv)
/** QEMU 11.0 wants the U bit in entries that lead to a table, too, where the specification has it clear. */
template <typename Format> struct for_qemu : Format {
  static constexpr std::uint64_t table(std::uint64_t phys) noexcept { return Format::table(phys) | 0x10; }
};
#endif

template <typename Format> void test_translation(board::driver &unit, const edu &one, const edu &two) {
  arena tables(reloco::span<std::uint64_t>(table_words.words), phys_type{phys(table_words)});
  const auto shape = unit.shape(Format::kind);
  if (!check(shape.has_value(), "page tables supported"))
    return;
  {
    iommu::page_table<Format, arena> table(tables);
    if (!check(table.try_init(*shape, 5) && unit.attach(one.id(), table.domain()), "device attached"))
      return;
    check(iommu::map(unit, table, iova, phys(pages[0]), 0x1000, access::read) &&
              iommu::map(unit, table, iova + 0x1000, phys(pages[1]), 0x1000, access::read_write) &&
              iommu::map(unit, table, iova + 0x3000, phys(pages[0]), 0x1000, access::read),
          "pages mapped");
    fill(pages[0], 0xA5A5'0000);
    fill(pages[1], 0);
    check(one.move(iova, iova + 0x1000) && holds(pages[1], 0xA5A5'0000), "DMA translated");

    fill(pages[1], 0x1111'0000);
    (void)one.move(iova + 0x1000, iova + 0x3000); // QEMU's VT-d reports no fault for a page it has read before.
    check(holds(pages[0], 0xA5A5'0000) && faulted(unit, one.id(), fault_reason::other, iova + 0x3000),
          "write to a read-only page refused and reported");
    fill(pages[1], 0);
    (void)two.move(iova, iova + 0x1000);
    check(holds(pages[1], 0) && faulted(unit, two.id(), fault_reason::device_blocked, 0),
          "a device that is not attached refused and reported");

    check(iommu::unmap(unit, table, iova + 0x1000, 0x1000).has_value(), "page unmapped");
    (void)one.move(iova, iova + 0x1000);
    check(holds(pages[1], 0) && faulted(unit, one.id(), fault_reason::other, iova + 0x1000),
          "the unmapped page not reached");
    check(iommu::map(unit, table, iova + 0x1000, phys(pages[2]), 0x1000, access::read_write).has_value(),
          "mapped anew");
    fill(pages[2], 0);
    check(one.move(iova, iova + 0x1000) && holds(pages[2], 0xA5A5'0000) && holds(pages[1], 0),
          "DMA goes to the new page");

    fill(large[300], 0);
    check(iommu::map(unit, table, iova + 0x20'0000, phys(large[0]), sizeof(large), access::read_write).has_value(),
          "2 MiB mapped");
    const auto there = table.translate(iova + 0x20'0000);
    check(there && there->left == 0x20'0000 && one.move(iova, iova + 0x20'0000 + 300 * 0x1000) &&
              holds(large[300], 0xA5A5'0000),
          "DMA to a large page");

    // An MSI is a write like any other, unless it goes where the PC's local APICs are.
    const pci::function fn(board::config(), one.where);
    const auto msi = fn.find_msi();
    fill(pages[2], 0);
    if (check(msi && *msi && fn.enable_msi(**msi, {iova + 0x1000, 0x55AA}), "MSI enabled")) {
      (void)one.regs.write(reg32{0x60}, 1u);
      board::env().barrier();
      check(*const_cast<volatile std::uint32_t *>(&pages[2].words[0]) == 0x55AA, "MSI translated");
      (void)one.regs.write(reg32{0x64}, 1u);
      (void)fn.disable_msi(**msi);
    }

    fill(pages[2], 0);
    check(unit.detach(one.id()).has_value(), "device detached");
    (void)one.move(iova, iova + 0x1000);
    check(holds(pages[2], 0) && faulted(unit, one.id(), fault_reason::device_blocked, 0),
          "the detached device refused");
  }
  check(tables.tables_in_use() == 0, "page tables freed");
}

/** What a hypervisor does for a guest that sets the device up. */
void test_passthrough(const pci::device &d, const edu &one) {
  hypervisor::passthrough_function fn(board::config(), d);
  check(fn.start().has_value(), "passthrough: device taken");
  (void)fn.write(0x10, 4, 0xFFFF'FFFF);
  const auto size = fn.read(0x10, 4);
  check(size && *size == 0xFFF0'0000, "passthrough: the guest sizes the BAR");
  (void)fn.write(0x10, 4, 0x5000'0000);
  const auto changed = fn.write(0x04, 2, 0x0006);
  check(changed && *changed == hypervisor::passthrough_change::memory && fn.bar(0).enabled &&
            fn.bar(0).guest_address == 0x5000'0000 && fn.bar(0).host_address == d.bars[0].cpu_address,
        "passthrough: the guest places it");
  const auto id = one.regs.read(reg32{std::uint64_t{0}});
  check(id && (*id & 0xFF) == 0xED, "passthrough: the device stays where it was");
}

#if defined(__x86_64__) || defined(__i386__)
/** Raises the MSI @p message, and returns whether vector @p vector arrived. */
bool arrives(const edu &from, const pci::msi_message &message, unsigned vector) {
  const pci::function fn(board::config(), from.where);
  const auto msi = fn.find_msi();
  if (!msi || !*msi || !fn.enable_msi(**msi, message))
    return false;
  const std::uint32_t before = interrupts[vector];
  (void)from.regs.write(reg32{0x60}, 1u);
  const std::uint64_t start = board::now_ms();
  while (interrupts[vector] == before && board::now_ms() - start < 20) {
  }
  (void)from.regs.write(reg32{0x64}, 1u);
  (void)fn.disable_msi(**msi);
  return interrupts[vector] != before;
}

void test_interrupts(io_space_ref<device_io_space> regs, dma_region dma, const edu &one, const edu &two) {
  const board::env env;
  const pci::msi_message plain{0xFEE0'0000, 0x51};
  {
    board::driver unit(regs, dma, env);
    check(unit.start() && arrives(one, plain, 0x51), "interrupts: any vector without remapping");
  }
  iommu::vtd_options opts;
  opts.remap_interrupts = true;
  board::driver unit(regs, dma, env, opts);
  if (!check(unit.start().has_value(), "interrupts: remapping on"))
    return;
  // Hardware refuses the old message now; QEMU lets it through.
  const auto r = unit.remap_interrupts(one.id(), 0x52, 0);
  if (!check(r.has_value(), "interrupts: one allowed"))
    return;
  check(arrives(one, r->message, 0x52), "interrupts: it arrives");
  check(!arrives(two, r->message, 0x52), "interrupts: not from another device");
  check(unit.release_interrupts(*r) && !arrives(one, r->message, 0x52), "interrupts: nor once released");
  check(unit.stop() && arrives(one, plain, 0x51), "interrupts: as before once stopped");
}
#endif

void test_all() {
  const pci::config_ref config = board::config();
  reloco::external_vector<pci::device> devices{reloco::span<pci::device>(device_records)};
  pci::scan_options scan;
  scan.last_bus = board::last_bus;
  const reloco::array<pci::host_window, 1> windows{board::memory_window};
  if (!check(pci::scan(config, scan, devices) && pci::assign_resources(config, windows.as_span(), devices),
             "PCI devices found"))
    return;
  const pci::device *found[2] = {};
  for (const pci::device &d : devices)
    if (d.vendor_id == 0x1234 && d.device_id == 0x11E8)
      found[found[0] != nullptr ? 1 : 0] = &d;
  if (!check(found[0] != nullptr && found[1] != nullptr, "two edu devices found"))
    return;
  const edu one(*found[0]), two(*found[1]);
  for (const edu *e : {&one, &two})
    (void)pci::function(config, e->where).set_command(pci::command::bus_master | pci::command::memory_space);

  auto window = board::map(board::iommu_base, board::iommu_size);
  const io_space_ref<device_io_space> regs(window);
  const dma_region dma(reloco::span<std::uint8_t>(memory.bytes), phys_addr<void, dma_bus_space>{phys(memory)});
  const board::env env;
  {
    board::driver unit(regs, dma, env);
    if (!check(unit.start().has_value(), "IOMMU started"))
      return;
    fill(pages[0], 0x2222'0000);
    fill(pages[1], 0);
    (void)one.move(phys(pages[0]), phys(pages[1]));
    check(holds(pages[1], 0) && faulted(unit, one.id(), fault_reason::device_blocked, 0), "all DMA refused at first");
#if defined(__x86_64__) || defined(__i386__)
    test_translation<iommu::vtd_second_stage>(unit, one, two);
#elif defined(__riscv)
    test_translation<for_qemu<iommu::riscv_first_stage>>(unit, one, two);
    test_translation<for_qemu<iommu::riscv_second_stage>>(unit, one, two);
#else
    test_translation<iommu::arm_stage1>(unit, one, two);
    test_translation<iommu::arm_stage2>(unit, one, two);
#endif
    fill(pages[0], 0x3333'0000);
    fill(pages[1], 0);
    check(unit.bypass(two.id()) && two.move(phys(pages[0]), phys(pages[1])) && holds(pages[1], 0x3333'0000),
          "a trusted device not translated");
    fill(pages[1], 0);
    check(unit.start().has_value(), "IOMMU restarted");
    (void)two.move(phys(pages[0]), phys(pages[1]));
    check(holds(pages[1], 0), "and refuses all DMA again");
    check(unit.stop() && two.move(phys(pages[0]), phys(pages[1])) && holds(pages[1], 0x3333'0000),
          "IOMMU stopped, DMA not translated");
  }
#if defined(__x86_64__) || defined(__i386__)
  test_interrupts(regs, dma, one, two);
#endif
  test_passthrough(*found[0], one);
}

} // namespace

void trap(unsigned long kind, void *) {
#if defined(__x86_64__) || defined(__i386__)
  if (kind >= 32) {
    interrupts[kind & 255] = interrupts[kind & 255] + 1;
    platform::end_of_interrupt();
    return;
  }
#endif
  rt::print("exception ");
  rt::print_hex(kind);
  rt::print("\n");
  platform::exit(100);
}

void kernel_main() {
#if defined(__x86_64__) || defined(__i386__)
  platform::begin_cpu();
  platform::enable_interrupts();
#endif
  rt::print("structo IOMMU test\n");
  test_all();
  rt::print(failures == 0 ? "all passed\n" : "FAILED\n");
  platform::exit(failures);
}
