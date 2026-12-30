// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file main.cpp
 * @brief Brings up QEMU's virt board (GICv3 with its ITS, the PCI Express host) and runs each driver's test. The
 * number of failed checks is the semihosting exit status.
 */

#include "board.hpp"
#include "platform.hpp"
#include "runtime.hpp"

#include <structo/arch/arm/gicv3.hpp>
#include <structo/arch/arm/gicv3_its.hpp>
#include <structo/hw/irqc_ref.hpp>
#include <structo/pci/config_space.hpp>

#include <cstdint>

void test_pci() noexcept;
void test_virtio_net() noexcept;
void test_nvme() noexcept;
void test_ahci() noexcept;
void test_usb() noexcept;

namespace {

namespace arm = structo::arch::arm;
namespace gic = structo::arch::arm::gic;
namespace pci = structo::pci;
using structo::hw::irq_config;
using structo::hw::irq_map_data;
using structo::hw::irq_polarity;
using structo::hw::irq_source;
using structo::hw::irq_trigger;
using structo::hw::irqc_ref;

// QEMU virt: the GIC, and the PCI Express host's windows with highmem=on.
constexpr std::uintptr_t gic_window = 0x0800'0000;
constexpr std::uint64_t its_offset = 0x8'0000;
constexpr std::uint64_t gicr_offset = 0xA'0000;
constexpr std::uint64_t ecam_address = 0x40'1000'0000;
constexpr reloco::array<pci::host_window, 3> host_windows{{
    {pci::window_kind::io, 0, 0x3EFF'0000, 0x1'0000},
    {pci::window_kind::memory32, 0x1000'0000, 0x1000'0000, 0x2EFF'0000},
    {pci::window_kind::memory64, 0x80'0000'0000, 0x80'0000'0000, 0x80'0000'0000},
}};

structo::mmio_space_backend gic_regs_window = board::map(gic_window, 0x100'0000);
structo::io_space_ref<structo::device_io_space> gic_regs(gic_regs_window);
using gic_t = arm::gicv3<platform::cpu_interface>;
gic_t the_gic(gic_regs, 0, gicr_offset, platform::make_cpu_interface(false));
arm::gicv3_its<gic_t> its(gic_regs, its_offset, gic_window);

reloco::array<gic::line, 512> gic_lines;
reloco::array<arm::gicv3_cpu, 1> gic_cpus{};
reloco::array<gic::line, board::max_vectors> lpi_lines;
reloco::array<std::uint64_t, 1> its_targets{};
alignas(4096) std::uint8_t lpi_properties[8192];
alignas(65536) std::uint8_t lpi_pending[65536];
alignas(65536) std::uint8_t its_commands[4096];
alignas(65536) std::uint8_t its_devices[65536];
alignas(65536) std::uint8_t its_collections[4096];
alignas(256) std::uint8_t itts[16][256];
unsigned next_vector = 0;
unsigned next_itt = 0;

structo::mmio_space_backend ecam_window = board::map(ecam_address, 256u << 20);
structo::io_space_ref<structo::device_io_space> ecam_regs(ecam_window);
pci::ecam<> the_ecam(ecam_regs, 0, 0, 255);
reloco::array<pci::device, 32> device_storage{};
reloco::external_vector<pci::device> found{reloco::span<pci::device>(device_storage)};

int failures = 0;

template <std::size_t N> gic::dma_buffer dma(std::uint8_t (&bytes)[N]) noexcept {
  return {reloco::span<std::uint8_t>(bytes, N),
          structo::phys_addr<void, structo::dma_bus_space>{
              static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&bytes[0]))}};
}

void on_vector(const irq_source &s) noexcept {
  const std::uint32_t n = s.irq() - gic::lpi_base;
  board::vector_hits[n] = board::vector_hits[n] + 1;
}

[[noreturn]] void finish() noexcept {
  platform::disable_interrupts();
  rt::print(failures == 0 ? "ALL PASSED\n" : "FAILED\n");
  platform::exit(failures);
}

bool start_interrupts() noexcept {
  auto info = the_gic.probe();
  if (!info || info->line_slots() > gic_lines.size())
    return false;
  gic::config cfg;
  cfg.security = gic::world::non_secure;
  if (!the_gic.try_init(cfg, {reloco::span<gic::line>(gic_lines.data(), info->line_slots()),
                              reloco::span<arm::gicv3_cpu>(gic_cpus.data(), 1)}))
    return false;
  if (!the_gic.try_init_lpis({reloco::span<gic::line>(lpi_lines.data(), lpi_lines.size()), dma(lpi_properties)},
                             dma(lpi_pending)))
    return false;
  if (!its.try_init(the_gic, {dma(its_commands), dma(its_devices), dma(its_collections),
                              reloco::span<std::uint64_t>(its_targets.data(), its_targets.size())}))
    return false;
  platform::enable_interrupts();
  return true;
}

} // namespace

namespace board {

volatile std::uint32_t vector_hits[max_vectors];

bool check(bool ok, const char *what) noexcept {
  rt::print(ok ? "  PASS " : "  FAIL ");
  rt::print(what);
  rt::print("\n");
  if (!ok)
    ++failures;
  return ok;
}

pci::config_ref config() noexcept { return pci::config_ref(the_ecam); }
const reloco::external_vector<pci::device> &devices() noexcept { return found; }

const pci::device *find(std::uint16_t vendor, std::uint16_t device) noexcept {
  for (std::size_t i = 0; i < found.size(); ++i)
    if (found[i].vendor_id == vendor && found[i].device_id == device)
      return &found[i];
  return nullptr;
}
const pci::device *find_class(std::uint32_t code) noexcept {
  for (std::size_t i = 0; i < found.size(); ++i)
    if (found[i].matches(code))
      return &found[i];
  return nullptr;
}

reloco::optional<msi_block> allocate_msi(pci::address where, unsigned events) noexcept {
  if (events == 0 || events > 8 || next_vector + events > max_vectors || next_itt >= 16)
    return reloco::nullopt;
  // The board's `msi-map` gives every function its requester ID as the ITS's DeviceID.
  if (!its.map_device(where.requester_id(), events < 2 ? 2 : events, dma(itts[next_itt])))
    return reloco::nullopt;
  irqc_ref pic(the_gic);
  msi_block b;
  b.first = next_vector;
  b.message = {its.doorbell(), 0};
  for (unsigned i = 0; i < events; ++i) {
    const auto source = pic.map_intr(irq_map_data::from_msi(next_vector + i));
    if (!source || !pic.setup_intr(*source, {irq_trigger::edge, irq_polarity::active_high}, on_vector) ||
        !its.map_event(where.requester_id(), i, gic::lpi_base + next_vector + i, 0))
      return reloco::nullopt;
  }
  next_vector += events;
  ++next_itt;
  return b;
}

std::uint32_t now_ms() noexcept {
  return static_cast<std::uint32_t>(platform::counter() / (platform::frequency() / 1000));
}

} // namespace board

extern "C" void gic_test_interrupt(int) { (void)the_gic.dispatch(); }
extern "C" void test_non_secure_main() {} // The shared startup code's other entry; this kernel never uses it.

extern "C" void test_main() {
  rt::print("\nstructo driver tests\n");
  if (!board::check(start_interrupts(), "board: GICv3 with LPIs and the ITS"))
    finish();
  const bool scanned = static_cast<bool>(pci::scan(board::config(), {}, found));
  if (!board::check(scanned && pci::assign_resources(board::config(), host_windows, found),
                    "board: PCI devices numbered and placed"))
    finish();
  test_pci();
  test_virtio_net();
  test_nvme();
  test_ahci();
  test_usb();
  finish();
}
