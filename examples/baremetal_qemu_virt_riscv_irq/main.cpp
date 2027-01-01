// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file main.cpp
 * @brief Tests `structo::arch::riscv::plic`, `aplic` and `imsic` on QEMU's virt board, at machine level and then at
 * supervisor level, with whichever interrupt controller the board has:
 *
 * - `aia=none`: the PLIC, through its machine-level and then its supervisor-level context of hart 0;
 * - `aia=aplic`: the APLIC in direct delivery mode, the machine-level root domain and then the supervisor-level
 *   domain, which the root delegates sources to;
 * - `aia=aplic-imsic`: the same domains in MSI delivery mode, each sending to hart 0's IMSIC interrupt file of its
 *   level (the root programs the MSI addresses), plus the IMSICs' own MSIs and IPIs.
 *
 * Each level: the 16550's transmit interrupt (source 10, a real level-triggered line), at machine level the Goldfish
 * RTC's alarm (source 11), a software-pended interrupt (APLIC source 20, IMSIC identity 201) masked and unmasked, an
 * IPI (IMSIC), handing an interrupt to a thread, and a save / power-loss / restore of the controller and hart
 * contexts. Machine level then keeps the RTC, arms it, hands the rest to supervisor level and drops to S-mode, which
 * runs the same checks through its own drivers and checks that the RTC's interrupt was taken by M-mode underneath
 * it.
 *
 * Machine level also runs the core-local devices it finds in the devicetree (`aclint.hpp`, `clint.hpp`): the machine
 * timer through `timer_ref` and `mtime` as a time source and clock, and MSWI IPIs through `irqc_ref`; supervisor
 * level runs the SSWI's IPIs. The result goes to the UART and is QEMU's exit status (0 = pass).
 */

#include "platform.hpp"
#include "runtime.hpp"

#include <structo/arch/riscv/aclint.hpp>
#include <structo/arch/riscv/aplic.hpp>
#include <structo/arch/riscv/imsic.hpp>
#include <structo/arch/riscv/imsic_csr.hpp>
#include <structo/arch/riscv/plic.hpp>
#include <structo/fdt_reader.hpp>
#include <structo/hw/clock_ref.hpp>
#include <structo/hw/irqc_ref.hpp>
#include <structo/hw/time_source_ref.hpp>
#include <structo/hw/timer_ref.hpp>
#include <structo/mmio_space.hpp>
#include <structo/sync/kernel_spin_lock.hpp>
#include <structo/sync/queue_rw_spin_lock.hpp>
#include <structo/sync/queue_spin_lock.hpp>
#include <structo/sync/rw_spin_lock.hpp>
#include <structo/sync/ticket_spin_lock.hpp>

#include <reloco/optional.hpp>

#include <cstdint>

namespace {

namespace riscv = structo::arch::riscv;
namespace irq = structo::arch::riscv::irq;
using irq::privilege;
using structo::hw::irq_config;
using structo::hw::irq_map_data;
using structo::hw::irq_polarity;
using structo::hw::irq_source;
using structo::hw::irq_trigger;
using structo::hw::irqc_ref;

// QEMU virt.
constexpr std::uintptr_t chip_base = 0x0c00'0000;    // The PLIC, or the machine-level APLIC domain...
constexpr std::uint64_t aplic_s_offset = 0x100'0000; // ... and the supervisor-level one at 0x0d00'0000.
constexpr std::uintptr_t imsic_m_base = 0x2400'0000; // Hart 0's machine-level interrupt file.
constexpr std::uintptr_t imsic_s_base = 0x2800'0000; // Hart 0's supervisor-level interrupt file.
constexpr std::uint32_t ndev = 95;                   // riscv,ndev / riscv,num-sources
constexpr std::uint32_t num_ids = 255;               // riscv,num-ids

constexpr std::uint32_t uart_source = platform::uart_source;
constexpr std::uint32_t rtc_source = platform::rtc_source;
constexpr std::uint32_t soft_source = 20; // An APLIC source nothing drives: pended by software.
constexpr std::uint32_t ipi_id = 200;     // IMSIC identities above the APLIC's sources.
constexpr std::uint32_t soft_msi = 201;

constexpr irq_config level{irq_trigger::level, irq_polarity::active_high};
constexpr irq_config edge{irq_trigger::edge, irq_polarity::active_high};

RELOCO_UNSAFE("the QEMU virt machine maps this device window for the whole run")
structo::mmio_space_backend chip_window(reinterpret_cast<void *>(chip_base), 0x200'0000);
structo::io_space_ref<structo::device_io_space> chip_regs(chip_window);
RELOCO_UNSAFE("the QEMU virt machine maps this device window for the whole run")
structo::mmio_space_backend imsic_m_window(reinterpret_cast<void *>(imsic_m_base), 0x1000);
structo::io_space_ref<structo::device_io_space> imsic_m_regs(imsic_m_window);
RELOCO_UNSAFE("the QEMU virt machine maps this device window for the whole run")
structo::mmio_space_backend imsic_s_window(reinterpret_cast<void *>(imsic_s_base), 0x1000);
structo::io_space_ref<structo::device_io_space> imsic_s_regs(imsic_s_window);

using plic_t = riscv::plic<>;
using aplic_t = riscv::aplic<>;
using m_imsic_t = riscv::imsic<riscv::machine_imsic_csr>;
using s_imsic_t = riscv::imsic<riscv::supervisor_imsic_csr>;

// One driver per level: the machine-level ones stay alive under supervisor level for the RTC.
plic_t m_plic(chip_regs, 0);
plic_t s_plic(chip_regs, 0);
aplic_t m_aplic(chip_regs, 0);
aplic_t s_aplic(chip_regs, aplic_s_offset);
m_imsic_t m_imsic(imsic_m_regs, {}, imsic_m_base);
s_imsic_t s_imsic(imsic_s_regs, {}, imsic_s_base);

// What only the devicetree knows.
const riscv::plic_context plic_contexts[] = {{0, privilege::machine}, {0, privilege::supervisor}};
const riscv::aplic_hart aplic_harts[] = {{0, 0}};
const riscv::imsic_hart imsic_files[] = {{0, 0x0}};

// Line storage, carved to what each driver's probe() reports.
irq::line line_pool[2048];
std::size_t line_pool_used = 0;
std::uint32_t context_pool[2048];

reloco::span<irq::line> take_lines(std::uint32_t highest) noexcept {
  const std::size_t n = std::size_t{highest} + 1;
  if (line_pool_used + n > sizeof(line_pool) / sizeof(line_pool[0]))
    return {};
  const reloco::span<irq::line> s =
      reloco::span<irq::line>(line_pool, sizeof(line_pool) / sizeof(line_pool[0])).subspan(line_pool_used, n);
  line_pool_used += n;
  return s;
}

enum class kind : std::uint8_t { plic, aplic, aplic_imsic };
kind board = kind::plic;

volatile std::uint32_t uart_hits = 0;
volatile std::uint32_t rtc_hits = 0;
volatile std::uint32_t soft_hits = 0;
volatile std::uint32_t deferred_hits = 0;
volatile std::uint32_t ipi_hits = 0;
volatile std::uint32_t stray = 0;
volatile bool uart_defers = false;
volatile int failures = 0;

using dispatch_fn = void (*)() noexcept;
dispatch_fn volatile m_dispatch = nullptr;
dispatch_fn volatile s_dispatch = nullptr;
void (*volatile defer_current)() noexcept = nullptr;

template <auto &D> void dispatch_with() noexcept { stray = stray + D.dispatch().unhandled; }
template <auto &D> void defer_with() noexcept { D.defer_to_thread(); }

void on_uart(const irq_source &) noexcept {
  if (uart_defers)
    defer_current(); // Left asserted: the thread quiets the device.
  else
    platform::uart_reg(platform::uart_ier) = 0;
  uart_hits = uart_hits + 1;
}
void on_rtc(const irq_source &) noexcept {
  platform::rtc_clear();
  rtc_hits = rtc_hits + 1;
}
void on_soft(const irq_source &) noexcept { soft_hits = soft_hits + 1; }
void on_deferred(const irq_source &) noexcept {
  defer_current();
  deferred_hits = deferred_hits + 1;
}
void on_ipi(const irq_source &) noexcept { ipi_hits = ipi_hits + 1; }

void uart_kick() noexcept { platform::uart_reg(platform::uart_ier) = platform::ier_thre; }

bool wait_for(const volatile std::uint32_t &counter, std::uint32_t value, std::uint32_t ms = 100) noexcept {
  const std::uint64_t deadline = platform::counter() + std::uint64_t{platform::ticks_per_ms} * ms;
  while (platform::counter() < deadline)
    if (counter >= value)
      return true;
  return counter >= value;
}
bool stays(const volatile std::uint32_t &counter, std::uint32_t value, std::uint32_t ms = 10) noexcept {
  (void)wait_for(counter, value + 1, ms);
  return counter == value;
}

void check(bool ok, const char *phase, const char *what) noexcept {
  rt::print(ok ? "  PASS " : "  FAIL ");
  rt::print(phase);
  rt::print(": ");
  rt::print(what);
  rt::print("\n");
  if (!ok)
    failures = failures + 1;
}
template <typename R> bool ok_or_report(const R &r, const char *phase, const char *what) noexcept {
  check(static_cast<bool>(r), phase, what);
  if (!r) {
    rt::print("    error: ");
    rt::print(reloco::error_name(r.error()));
    rt::print("\n");
  }
  return static_cast<bool>(r);
}

template <typename D> const irq_source *source_of(D &d, std::uint32_t id) noexcept {
  auto s = irqc_ref(d).map_intr(irq_map_data::from_gsi(id));
  return s ? &s->get() : nullptr;
}

// ============================================================================
// Checks shared by the drivers
// ============================================================================

/** The UART's (and at machine level the RTC's) real interrupts through @p d. */
template <typename D> void device_checks(D &d, const char *phase, std::uint32_t sources, bool machine) noexcept {
  irqc_ref pic(d);
  auto caps = pic.capabilities();
  check(caps && caps->max_sources == sources, phase, "capabilities report the sources probed");
  const irq_source *uart = source_of(d, uart_source);
  check(uart != nullptr && static_cast<bool>(pic.setup_intr(*uart, level, on_uart)), phase,
        "16550 source 10 set up (level)");
  if (uart == nullptr)
    return;
  uart_hits = 0;
  uart_kick();
  check(wait_for(uart_hits, 1), phase, "16550 transmit interrupt (a real wired source)");
  (void)pic.teardown_intr(*uart);
  if (!machine)
    return;
  const irq_source *rtc = source_of(d, rtc_source);
  check(rtc != nullptr && static_cast<bool>(pic.setup_intr(*rtc, level, on_rtc)), phase,
        "Goldfish RTC source 11 set up");
  if (rtc == nullptr)
    return;
  rtc_hits = 0;
  platform::rtc_alarm_in(1);
  check(wait_for(rtc_hits, 1), phase, "RTC alarm interrupt");
  (void)pic.teardown_intr(*rtc);
}

/** A software-pended edge interrupt @p id of @p d: delivered, masked (stays quiet), unmasked (delivered). */
template <typename D> void pend_checks(D &d, std::uint32_t id, const char *phase, const char *what) noexcept {
  irqc_ref pic(d);
  auto s = pic.map_intr(irq_map_data::from_gsi(id));
  if (!ok_or_report(s, phase, what))
    return;
  soft_hits = 0;
  check(static_cast<bool>(pic.setup_intr(*s, edge, on_soft)) && static_cast<bool>(d.set_pending(id, true)) &&
            wait_for(soft_hits, 1),
        phase, "software-pended interrupt delivered");
  check(static_cast<bool>(pic.disable_intr(*s)) && static_cast<bool>(d.set_pending(id, true)) && stays(soft_hits, 1),
        phase, "masked, it stays quiet");
  check(static_cast<bool>(pic.enable_intr(*s)) && wait_for(soft_hits, 2), phase, "unmasking delivers it");
  (void)pic.teardown_intr(*s);
}

/** A software-pended interrupt @p id handed to a thread: masked until `post_ithread`. */
template <auto &D> void defer_checks(std::uint32_t id, const char *phase) noexcept {
  irqc_ref pic(D);
  auto s = pic.map_intr(irq_map_data::from_gsi(id));
  if (!s)
    return;
  defer_current = defer_with<D>;
  deferred_hits = 0;
  check(static_cast<bool>(pic.setup_intr(*s, edge, on_deferred)) && static_cast<bool>(D.set_pending(id, true)) &&
            wait_for(deferred_hits, 1),
        phase, "interrupt deferred to a thread");
  const auto enabled = D.enabled(id);
  check(enabled && !*enabled, phase, "deferred interrupt is masked until its thread is done");
  check(static_cast<bool>(D.set_pending(id, true)) && stays(deferred_hits, 1), phase,
        "it does not fire again meanwhile");
  check(static_cast<bool>(pic.post_ithread(*s)) && wait_for(deferred_hits, 2), phase,
        "post_ithread unmasks it and the pending one is taken");
  (void)pic.post_ithread(*s);
  (void)pic.teardown_intr(*s);
}

// ============================================================================
// PLIC
// ============================================================================

template <auto &D, privilege Level> void run_plic(const char *phase) noexcept {
  riscv::plic_config cfg;
  cfg.level = Level;
  cfg.init_controller = Level == privilege::machine; // Supervisor level keeps firmware's priorities.
  auto info = D.probe(ndev);
  if (!ok_or_report(info, phase, "PLIC probe"))
    return;
  if (!ok_or_report(D.try_init(cfg, {take_lines(info->sources), plic_contexts}, ndev), phase, "try_init"))
    return;
  (Level == privilege::machine ? m_dispatch : s_dispatch) = dispatch_with<D>;
  platform::enable_interrupts<Level>();
  device_checks(D, phase, info->sources, Level == privilege::machine);
  check(D.set_pending(uart_source, true).error() == reloco::error::unsupported_operation, phase,
        "PLIC pending bits are read-only: set_pending refused");

  // Deferral: the handler leaves the UART asserted; claimed and not completed, it is not forwarded again.
  irqc_ref pic(D);
  const irq_source *uart = source_of(D, uart_source);
  if (uart == nullptr)
    return;
  defer_current = defer_with<D>;
  uart_defers = true;
  uart_hits = 0;
  check(static_cast<bool>(pic.setup_intr(*uart, level, on_uart)), phase, "16550 set up to defer to a thread");
  uart_kick();
  check(wait_for(uart_hits, 1), phase, "16550 interrupt deferred to a thread");
  platform::uart_reg(platform::uart_ier) = 0; // A new request from the device while the interrupt is claimed...
  uart_kick();
  check(stays(uart_hits, 1), phase, "... is not forwarded: claimed and not yet completed");
  platform::uart_reg(platform::uart_ier) = 0; // The thread quiets the device...
  uart_defers = false;
  check(static_cast<bool>(pic.post_ithread(*uart)), phase, "... and completes it (post_ithread)");
  uart_hits = 0;
  uart_kick();
  check(wait_for(uart_hits, 1), phase, "completed: the next interrupt is forwarded");

  // Suspend and the hart going offline: save, lose the state, restore.
  const std::size_t all = D.context_words();
  const std::size_t hart = D.hart_context_words();
  if (all + hart > sizeof(context_pool) / sizeof(context_pool[0]))
    return check(false, phase, "contexts fit the pool");
  const reloco::span<std::uint32_t> pool(context_pool, sizeof(context_pool) / sizeof(context_pool[0]));
  bool ok = static_cast<bool>(D.save(pool.first(all))) && static_cast<bool>(D.save_hart(pool.subspan(all, hart))) &&
            static_cast<bool>(D.try_disable_hart());
  (void)D.set_priority(uart_source, 0);
  (void)D.set_enabled(uart_source, false);
  ok =
      ok && static_cast<bool>(D.restore(pool.first(all))) && static_cast<bool>(D.restore_hart(pool.subspan(all, hart)));
  check(ok, phase, "controller and hart contexts saved and restored");
  const auto prio = D.priority(uart_source);
  check(prio && *prio == 1, phase, "source priority restored");
  uart_hits = 0;
  uart_kick();
  check(wait_for(uart_hits, 1), phase, "16550 interrupt delivered after restore");
  (void)pic.teardown_intr(*uart);
  check(stray == 0, phase, "no interrupt without a handler");
}

// ============================================================================
// APLIC (direct or MSI delivery) and IMSIC
// ============================================================================

template <auto &A> void aplic_context_checks(const char *phase) noexcept {
  irqc_ref pic(A);
  auto s = pic.map_intr(irq_map_data::from_gsi(soft_source));
  if (!s)
    return;
  soft_hits = 0;
  (void)pic.setup_intr(*s, edge, on_soft);
  const std::size_t all = A.context_words();
  const std::size_t hart = A.hart_context_words();
  const reloco::span<std::uint32_t> pool(context_pool, sizeof(context_pool) / sizeof(context_pool[0]));
  bool ok = static_cast<bool>(A.save(pool.first(all))) && static_cast<bool>(A.save_hart(pool.subspan(all, hart))) &&
            static_cast<bool>(A.try_disable_hart());
  (void)A.set_enabled(soft_source, false);
  (void)A.set_trigger(soft_source, level); // What power loss would do: a different mode, masked.
  ok =
      ok && static_cast<bool>(A.restore(pool.first(all))) && static_cast<bool>(A.restore_hart(pool.subspan(all, hart)));
  check(ok, phase, "APLIC domain and hart contexts saved and restored");
  check(static_cast<bool>(A.set_pending(soft_source, true)) && wait_for(soft_hits, 1), phase,
        "source 20 edge-triggered and enabled again after restore");
  (void)pic.teardown_intr(*s);
}

template <auto &M> void imsic_checks(const char *phase) noexcept {
  pend_checks(M, soft_msi, phase, "IMSIC identity 201 mapped");
  irqc_ref pic(M);
  auto ipi = pic.map_intr(irq_map_data::from_msi(ipi_id));
  if (!ipi)
    return;
  ipi_hits = 0;
  const std::uint64_t self = 1; // Hart 0.
  check(static_cast<bool>(pic.setup_intr(*ipi, edge, on_ipi)) &&
            static_cast<bool>(pic.send_ipi(reloco::span<const std::uint64_t>(&self, 1), {}, ipi_id)) &&
            wait_for(ipi_hits, 1),
        phase, "IPI to itself through its interrupt file");
  (void)pic.teardown_intr(*ipi);
  defer_checks<M>(soft_msi, phase);

  // Hart going offline: its file saved (pending MSIs included), lost, restored.
  auto s = pic.map_intr(irq_map_data::from_msi(soft_msi));
  if (!s)
    return;
  soft_hits = 0;
  (void)pic.setup_intr(*s, edge, on_soft);
  const std::size_t words = M.hart_context_words();
  const reloco::span<std::uint32_t> pool(context_pool, words);
  bool ok = static_cast<bool>(M.save_hart(pool)) && static_cast<bool>(M.try_disable_hart());
  (void)M.set_enabled(soft_msi, false);
  ok = ok && static_cast<bool>(M.restore_hart(pool));
  check(ok, phase, "IMSIC hart context saved and restored");
  check(static_cast<bool>(M.set_pending(soft_msi, true)) && wait_for(soft_hits, 1), phase,
        "identity 201 delivered after restore");
  (void)pic.teardown_intr(*s);
}

template <auto &A, auto &M, privilege Level> void run_aplic(const char *phase) noexcept {
  const bool msi = board == kind::aplic_imsic;
  auto info = A.probe(ndev);
  if (!ok_or_report(info, phase, "APLIC probe"))
    return;
  rt::print(msi ? "    APLIC in MSI delivery mode\n" : "    APLIC in direct delivery mode\n");
  riscv::aplic_config cfg;
  cfg.delivery = msi ? riscv::aplic_delivery::msi : riscv::aplic_delivery::direct;
  if (msi && Level == privilege::machine) { // The root domain tells the APLIC where the interrupt files are.
    cfg.program_msi_addresses = true;
    cfg.msi_addresses.machine_base = imsic_m_base;
    cfg.msi_addresses.supervisor_base = imsic_s_base;
  }
  if (msi) {
    auto files = M.probe(num_ids);
    if (!ok_or_report(files, phase, "IMSIC probe"))
      return;
    if (!ok_or_report(M.try_init({}, {take_lines(files->ids), imsic_files}, num_ids), phase, "IMSIC try_init"))
      return;
  }
  if (!ok_or_report(A.try_init(cfg, {take_lines(info->sources), aplic_harts}, ndev), phase, "APLIC try_init"))
    return;
  if (msi && !ok_or_report(A.connect(M), phase, "APLIC connected to the IMSIC"))
    return;
  (Level == privilege::machine ? m_dispatch : s_dispatch) = msi ? dispatch_with<M> : dispatch_with<A>;
  platform::enable_interrupts<Level>();
  device_checks(A, phase, info->sources, Level == privilege::machine);
  pend_checks(A, soft_source, phase, "APLIC source 20 mapped");
  defer_checks<A>(soft_source, phase);
  aplic_context_checks<A>(phase);
  if (msi)
    imsic_checks<M>(phase);
  check(stray == 0, phase, "no interrupt without a handler");
}

// ============================================================================
// Machine level hands over to supervisor level
// ============================================================================

/** The PLIC's contexts are per level already: nothing to hand over. */
void delegate_rest(plic_t &) noexcept {}
/** The root APLIC domain delegates the UART and the software source to its child, the supervisor-level domain. */
void delegate_rest(aplic_t &d) noexcept {
  irqc_ref pic(d);
  bool ok = true;
  for (const std::uint32_t s : {uart_source, soft_source}) {
    const irq_source *src = source_of(d, s);
    ok = ok && src != nullptr &&
         static_cast<bool>(pic.assign_security_domain(*src, structo::hw::irq_security_domain{1}));
  }
  check(ok, "machine", "sources 10 and 20 delegated to the supervisor-level domain");
  const auto child = d.delegated(uart_source);
  check(child && child->has_value() && **child == 0, "machine", "source 10 reads back delegated to child 0");
  check(d.set_enabled(uart_source, true).error() == reloco::error::permission_denied, "machine",
        "the root cannot enable a delegated source");
}

/** Machine level keeps the RTC (armed, taken by M-mode while S-mode runs) and gives the rest to supervisor level. */
template <typename D> void hand_over(D &d) noexcept {
  irqc_ref pic(d);
  const irq_source *rtc = source_of(d, rtc_source);
  check(rtc != nullptr && static_cast<bool>(pic.setup_intr(*rtc, level, on_rtc)), "machine",
        "RTC kept at machine level");
  delegate_rest(d);
  rtc_hits = 0;
  platform::rtc_alarm_in(20);
}

// ============================================================================
// ACLINT / CLINT, found through the devicetree
// ============================================================================

// One window over the core-local devices: the CLINT or ACLINT MSWI/MTIMER at 0x0200'0000, the SSWI at 0x02f0'0000.
constexpr std::uint64_t local_base = 0x0200'0000;
constexpr std::uint64_t local_size = 0x100'0000;
RELOCO_UNSAFE("the QEMU virt machine maps this device window for the whole run")
structo::mmio_space_backend local_window(reinterpret_cast<void *>(static_cast<std::uintptr_t>(local_base)), local_size);
structo::io_space_ref<structo::device_io_space> local_regs(local_window);

/** What the devicetree says: bus addresses (0 if absent) and the timebase. */
struct local_devices {
  std::uint64_t mtime = 0;
  std::uint64_t mtimecmp = 0;
  std::uint64_t mswi = 0;
  std::uint64_t sswi = 0;
  bool clint = false;
  std::uint32_t timebase = 0;
};
local_devices locals;

bool named(reloco::string_view name, const char *want) noexcept {
  std::size_t i = 0;
  for (; want[i] != '\0'; ++i)
    if (i >= name.size() || name[i] != want[i])
      return false;
  return i == name.size();
}
/** Whether a `compatible` list (NUL-terminated strings) has @p want. */
bool lists(reloco::span<const std::byte> list, const char *want) noexcept {
  std::size_t at = 0;
  while (at < list.size()) {
    std::size_t i = 0;
    while (at + i < list.size() && want[i] != '\0' && static_cast<char>(list[at + i]) == want[i])
      ++i;
    if (want[i] == '\0' && at + i < list.size() && list[at + i] == std::byte{0})
      return true;
    while (at < list.size() && list[at] != std::byte{0})
      ++at;
    ++at;
  }
  return false;
}
/** The address of `reg` entry @p n (virt's /soc: two address cells, two size cells). */
std::uint64_t reg_address(reloco::span<const std::byte> reg, std::size_t n) noexcept {
  std::uint64_t v = 0;
  for (std::size_t i = 0; i < 8 && 16 * n + i < reg.size(); ++i)
    v = (v << 8) | static_cast<std::uint8_t>(reg[16 * n + i]);
  return v;
}

struct node_props {
  bool clint = false, mtimer = false, mswi = false, sswi = false;
  reloco::span<const std::byte> reg{};
};
void take(const node_props &n) noexcept {
  if (n.clint) {
    locals.clint = true;
    locals.mswi = reg_address(n.reg, 0) + riscv::aclint_regs::clint_msip;
    locals.mtimecmp = reg_address(n.reg, 0) + riscv::aclint_regs::clint_mtimecmp;
    locals.mtime = reg_address(n.reg, 0) + riscv::aclint_regs::clint_mtime;
  }
  if (n.mtimer) { // reg: mtime, then the mtimecmp array.
    locals.mtime = reg_address(n.reg, 0);
    locals.mtimecmp = reg_address(n.reg, 1);
  }
  if (n.mswi)
    locals.mswi = reg_address(n.reg, 0);
  if (n.sswi)
    locals.sswi = reg_address(n.reg, 0);
}

/** Walks the devicetree QEMU passes: the timebase, and the CLINT or the ACLINT devices. Properties come before a
 * node's children, so a node is complete at the next node boundary. */
bool discover(const void *fdt) noexcept {
  if (fdt == nullptr)
    return false;
  const auto *bytes = static_cast<const std::byte *>(fdt);
  const auto size = structo::fdt::fdt_reader::try_probe_size(reloco::span<const std::byte>(bytes, 40));
  if (!size)
    return false;
  auto made = structo::fdt::fdt_reader::try_create(reloco::span<const std::byte>(bytes, *size));
  if (!made)
    return false;
  node_props node;
  for (auto ev : *made) {
    if (!ev)
      return false;
    if (ev->kind != structo::fdt::fdt_event_kind::property) {
      take(node);
      node = {};
      continue;
    }
    const auto &prop = ev->prop;
    if (named(prop.name, "compatible")) {
      node.clint = lists(prop.value, "riscv,clint0") || lists(prop.value, "sifive,clint0");
      node.mtimer = lists(prop.value, "riscv,aclint-mtimer");
      node.mswi = lists(prop.value, "riscv,aclint-mswi");
      node.sswi = lists(prop.value, "riscv,aclint-sswi");
    } else if (named(prop.name, "reg")) {
      node.reg = prop.value;
    } else if (named(prop.name, "timebase-frequency")) {
      const auto hz = prop.try_as_u32();
      if (hz)
        locals.timebase = *hz;
    }
  }
  return locals.timebase != 0 && locals.mtime != 0;
}

bool local(std::uint64_t address) noexcept { return address >= local_base && address < local_base + local_size; }

using mtimer_t = riscv::aclint_mtimer<>;
using mswi_t = riscv::aclint_mswi<>;
using sswi_t = riscv::aclint_sswi<>;
reloco::optional<mtimer_t> mtimer;
reloco::optional<mswi_t> mswi;
reloco::optional<sswi_t> sswi;

const std::uint32_t local_harts[] = {0}; // interrupts-extended: hart index 0 is hart 0.
riscv::aclint_timer_slot timer_slots[1];
irq::line mswi_lines[1 + 4];
irq::line sswi_lines[1 + 4];
riscv::aclint_ipi_word mswi_pending[1];
riscv::aclint_ipi_word sswi_pending[1];

volatile std::uint32_t ticks = 0;
volatile std::uint32_t swi_hits = 0;
volatile std::uint32_t swi_traps = 0;
dispatch_fn volatile m_swi = nullptr;
dispatch_fn volatile s_swi = nullptr;

void on_tick() noexcept { ticks = ticks + 1; }
void on_swi(const irq_source &) noexcept { swi_hits = swi_hits + 1; }
template <auto &O> void swi_dispatch_with() noexcept { stray = stray + (*O).dispatch().unhandled; }
template <auto &O> void defer_on() noexcept { (*O).defer_to_thread(); }

/** The machine timer: mtime as a time source and clock, then the calling hart's timer through timer_ref. */
void timer_checks() noexcept {
  const char *phase = "machine timer";
  if (!local(locals.mtime) || !local(locals.mtimecmp))
    return check(false, phase, "MTIMER inside the core-local window");
  mtimer.emplace(local_regs, riscv::aclint_mtimer_layout{locals.mtimecmp - local_base, locals.mtime - local_base});
  mtimer_t &mt = *mtimer;
  if (!ok_or_report(mt.try_init({locals.timebase}, {local_harts, timer_slots}), phase, "MTIMER try_init"))
    return;

  structo::hw::time_source_ref source(mt);
  structo::hw::clock_ref clock(mt);
  const auto before = source.try_now();
  const std::uint64_t csr = platform::counter();
  const auto after = clock.read();
  check(before && after && before->raw() <= csr && csr <= after->raw(), phase,
        "mtime (time_source_ref, clock_ref) agrees with the time CSR");
  const auto hz = clock.frequency_hz();
  check(hz && *hz == locals.timebase, phase, "clock frequency is the devicetree's timebase");

  structo::hw::timer_ref t(mt);
  const auto caps = t.capabilities();
  check(caps && caps->is_per_cpu && caps->supports_callback, phase, "per-hart timer with a callback");
  (void)t.set_callback(on_tick);
  platform::mie_set(platform::mie_mtie);
  ticks = 0;
  check(static_cast<bool>(t.start(reloco::duration::from_millis(2))) && wait_for(ticks, 1, 50), phase,
        "one-shot: the machine timer interrupt calls back");
  const auto active = t.is_active();
  check(active && !*active && static_cast<bool>(t.try_wait()) && stays(ticks, 1, 5), phase,
        "one-shot: fired once, then inactive");
  ticks = 0;
  check(static_cast<bool>(t.start_periodic(reloco::duration::from_millis(1))) && wait_for(ticks, 5, 50), phase,
        "periodic 1 ms: five expiries");
  (void)t.cancel();
  const std::uint32_t n = ticks;
  check(stays(ticks, n, 5), phase, "cancel stops it");
  (void)t.start(reloco::duration::from_millis(10));
  const auto left = t.remaining();
  check(left && *left <= reloco::duration::from_millis(10) && *left > reloco::duration::from_millis(5), phase,
        "remaining() counts down");
  (void)t.cancel();

  platform::mie_clear(platform::mie_mtie);
  ticks = 0;
  check(static_cast<bool>(t.start(reloco::duration::from_millis(1))) && static_cast<bool>(t.wait(10'000'000)) &&
            ticks == 1,
        phase, "polled: wait() sees the expiry with the interrupt masked");
  platform::mie_set(platform::mie_mtie);

  // The hart going offline and back.
  ticks = 0;
  std::uint32_t hart_ctx[mtimer_t::hart_context_words()];
  bool ok = static_cast<bool>(t.start(reloco::duration::from_millis(3))) && static_cast<bool>(mt.save_hart(hart_ctx)) &&
            static_cast<bool>(mt.try_disable_hart());
  check(ok && stays(ticks, 0, 6), phase, "hart offline: its compare disarmed, the timer stays quiet");
  check(static_cast<bool>(mt.restore_hart(hart_ctx)) && wait_for(ticks, 1, 5), phase,
        "hart back: the deadline that passed fires at once");

  // Suspend: the MTIMER loses mtime and the compares.
  ticks = 0;
  const reloco::span<std::uint32_t> pool =
      reloco::span<std::uint32_t>(context_pool, sizeof(context_pool) / sizeof(context_pool[0]))
          .first(mt.context_words());
  platform::disable_interrupts<privilege::machine>();
  ok = static_cast<bool>(t.start(reloco::duration::from_millis(5)));
  const auto saved = mt.now(); // save() records mtime a little later than this.
  ok = ok && static_cast<bool>(mt.save(pool));
  (void)mt.set_time(0);
  (void)mt.set_compare(0, 0);
  ok = ok && static_cast<bool>(mt.restore(pool));
  const auto resumed = mt.now();
  platform::enable_interrupts<privilege::machine>();
  check(ok && saved && resumed && *resumed >= *saved, phase, "suspend: mtime restored, never backwards");
  check(wait_for(ticks, 1, 50) && stays(ticks, 1, 3), phase, "the timer armed before suspend fires once after it");
  platform::mie_clear(platform::mie_mtie);
  check(stray == 0, phase, "no stray timer interrupt");
}

/** IPIs through an MSWI (machine level) or SSWI (supervisor level): identities multiplexed on its interrupt. */
template <auto &O, privilege Level>
void swi_checks(const char *phase, reloco::span<irq::line> lines, reloco::span<riscv::aclint_ipi_word> pending,
                unsigned long enable_bit) noexcept {
  auto &d = *O;
  if (!ok_or_report(d.try_init({4}, {lines, local_harts, pending}), phase, "try_init"))
    return;
  (Level == privilege::machine ? m_swi : s_swi) = swi_dispatch_with<O>;
  if constexpr (Level == privilege::machine)
    platform::mie_set(enable_bit);
  else
    platform::sie_set(enable_bit);
  irqc_ref pic(d);
  const auto caps = pic.capabilities();
  check(caps && caps->supports_ipi && caps->max_sources == 4, phase, "4 IPI identities");
  const irq_source *ids[5] = {};
  bool ok = true;
  for (std::uint32_t id = 1; id <= 4; ++id) {
    ids[id] = source_of(d, id);
    ok = ok && ids[id] != nullptr && static_cast<bool>(pic.setup_intr(*ids[id], edge, id == 4 ? on_deferred : on_swi));
  }
  check(ok, phase, "identities 1 .. 4 set up");
  if (!ok)
    return;

  swi_hits = 0;
  const std::uint64_t self = 1;
  check(static_cast<bool>(pic.send_ipi(reloco::span<const std::uint64_t>(&self, 1), {}, 1)) && wait_for(swi_hits, 1),
        phase, "IPI to itself");

  platform::disable_interrupts<Level>();
  swi_hits = 0;
  const std::uint32_t traps = swi_traps;
  (void)d.send_to(0, 3);
  (void)d.send_to(0, 1);
  (void)d.send_to(0, 2);
  platform::enable_interrupts<Level>();
  check(wait_for(swi_hits, 3) && stays(swi_hits, 3) && swi_traps == traps + 1, phase,
        "three identities, one software interrupt, three handlers");

  swi_hits = 0;
  check(static_cast<bool>(pic.disable_intr(*ids[1])) && static_cast<bool>(d.send_to(0, 1)) && stays(swi_hits, 0), phase,
        "masked: it stays quiet");
  const auto held = d.pending(1);
  check(held && *held, phase, "... and pending");
  check(static_cast<bool>(pic.enable_intr(*ids[1])) && wait_for(swi_hits, 1), phase, "unmasking raises it again");

  defer_current = defer_on<O>;
  deferred_hits = 0;
  check(static_cast<bool>(d.send_to(0, 4)) && wait_for(deferred_hits, 1), phase, "IPI deferred to a thread");
  const auto masked = d.enabled(4);
  check(masked && !*masked && static_cast<bool>(d.send_to(0, 4)) && stays(deferred_hits, 1), phase,
        "masked until its thread is done; a new one waits");
  check(static_cast<bool>(pic.post_ithread(*ids[4])) && wait_for(deferred_hits, 2), phase,
        "post_ithread: the waiting one is taken");
  (void)pic.post_ithread(*ids[4]);

  platform::disable_interrupts<Level>();
  swi_hits = 0;
  std::uint32_t hart_ctx[1];
  ok = static_cast<bool>(d.save_hart(hart_ctx)) && static_cast<bool>(d.try_disable_hart()) &&
       static_cast<bool>(d.send_to(0, 2)) && static_cast<bool>(d.try_disable_hart()); // The raise lost with power.
  ok = ok && static_cast<bool>(d.restore_hart(hart_ctx));
  platform::enable_interrupts<Level>();
  check(ok && wait_for(swi_hits, 1), phase, "hart back online: an IPI sent while it was off is taken");

  for (std::uint32_t id = 1; id <= 4; ++id)
    (void)pic.teardown_intr(*ids[id]);
  if constexpr (Level == privilege::machine)
    platform::mie_clear(enable_bit);
  else
    platform::sie_clear(enable_bit);
  check(stray == 0, phase, "no IPI without a handler");
}

/** Machine level's core-local devices. */
void local_machine_checks() noexcept {
  rt::print(locals.clint ? "  CLINT" : locals.mswi != 0 ? "  ACLINT MTIMER + MSWI" : "  ACLINT MTIMER");
  rt::print(locals.sswi != 0 ? " + SSWI\n" : "\n");
  timer_checks();
  if (locals.mswi == 0)
    return;
  if (!local(locals.mswi))
    return check(false, "machine IPIs", "MSWI inside the core-local window");
  mswi.emplace(local_regs, locals.mswi - local_base);
  swi_checks<mswi, privilege::machine>("machine IPIs", mswi_lines, mswi_pending, platform::mie_msie);
}

[[noreturn]] void finish() noexcept {
  platform::disable_interrupts<privilege::supervisor>();
  rt::print(failures == 0 ? "ALL PASSED\n" : "FAILED\n");
  platform::exit(failures);
}

kind detect() noexcept {
  const std::uint32_t first = *reinterpret_cast<volatile std::uint32_t *>(chip_base);
  if ((first >> 24) != 0x80) // An APLIC domaincfg reads 0x80 in its top byte; PLIC source 0's priority reads 0.
    return kind::plic;
  const auto info = m_aplic.probe(ndev);
  return info && !info->direct ? kind::aplic_imsic : kind::aplic;
}

} // namespace

extern "C" void drop_to_supervisor(void (*entry)(), void *stack_top);
extern "C" void supervisor_entry();
extern "C" char __s_stack_top[];

extern "C" void riscv_irq_trap(unsigned long cause, unsigned long epc, unsigned long from_supervisor) {
  constexpr unsigned long interrupt = 1ul << (sizeof(unsigned long) * 8 - 1);
  if ((cause & interrupt) == 0) {
    rt::print("\nunexpected exception ");
    rt::print_hex(cause);
    rt::print(" at ");
    rt::print_hex(epc);
    rt::print("\n");
    platform::exit(101);
  }
  const unsigned long code = cause & 0xFF;
  if (from_supervisor == 0 && code == 7) { // Machine timer
    if (!mtimer || !mtimer->handle_interrupt())
      stray = stray + 1;
    return;
  }
  const dispatch_fn swi = from_supervisor == 0 && code == 3   ? m_swi
                          : from_supervisor != 0 && code == 1 ? s_swi
                                                              : nullptr;
  if (swi != nullptr) {
    swi_traps = swi_traps + 1;
    return swi();
  }
  const dispatch_fn fn = from_supervisor == 0 && code == 11  ? m_dispatch
                         : from_supervisor != 0 && code == 9 ? s_dispatch
                                                             : nullptr;
  if (fn != nullptr)
    fn();
  else
    stray = stray + 1;
}

/** The least that the locks need: no limits of their own. */
struct lock_traits {
  using owner_type = std::uintptr_t;
  static owner_type current_owner() noexcept { return 1; }
};
/** The spin locks. Above all that they link: RV32 has no 64-bit atomics, and there is no libatomic here. */
void lock_checks() noexcept {
  namespace sync = structo::sync;
  const sync::kernel_spin_lock<lock_traits> plain;
  plain.lock();
  plain.unlock();
  check(plain.try_lock(), "locks", "kernel_spin_lock");
  plain.unlock();
  const sync::ticket_spin_lock<lock_traits> ticket(~std::uintptr_t{0});
  ticket.lock();
  const bool is_taken = !ticket.try_lock();
  ticket.unlock(); // the next ticket is 0
  check(is_taken && ticket.try_lock(), "locks", "ticket_spin_lock, and its tickets wrap around");
  ticket.unlock();
  const sync::queue_spin_lock<lock_traits> queue;
  sync::queue_spin_lock<lock_traits>::node n;
  queue.lock(n);
  check(queue.is_locked_by_current(), "locks", "queue_spin_lock");
  queue.unlock(n);
  const sync::rw_spin_lock<lock_traits> rw;
  rw.write_lock();
  rw.write_unlock();
  rw.read_lock();
  check(!rw.try_write_lock(), "locks", "rw_spin_lock");
  rw.read_unlock();
  const sync::queue_rw_spin_lock<lock_traits> queue_rw;
  sync::queue_rw_spin_lock<lock_traits>::node w;
  queue_rw.write_lock(w);
  check(!queue_rw.try_read_lock(), "locks", "queue_rw_spin_lock");
  queue_rw.write_unlock(w);
}

extern "C" void test_main(const void *devicetree) {
  rt::print("\nstructo RISC-V interrupt controller test (" STRUCTO_TEST_ARCH ")\n");
  check(discover(devicetree), "devicetree", "timebase and the core-local devices found");
  lock_checks();
  board = detect();
  rt::print(board == kind::plic ? "  PLIC" : board == kind::aplic ? "  APLIC" : "  APLIC + IMSIC");
  rt::print(", machine level\n");
  switch (board) {
  case kind::plic:
    run_plic<m_plic, privilege::machine>("machine");
    break;
  case kind::aplic:
  case kind::aplic_imsic:
    run_aplic<m_aplic, m_imsic, privilege::machine>("machine");
    break;
  }
  local_machine_checks();
  if (failures != 0)
    finish();
  platform::disable_interrupts<privilege::machine>();
  if (board == kind::plic)
    hand_over(m_plic);
  else
    hand_over(m_aplic);
  platform::enable_interrupts<privilege::machine>(); // Taken in M-mode whatever S-mode does.
  rt::print("  -> supervisor level\n");
  drop_to_supervisor(supervisor_entry, __s_stack_top);
}

extern "C" void supervisor_entry() {
  rt::print("  in S-mode\n");
  switch (board) {
  case kind::plic:
    run_plic<s_plic, privilege::supervisor>("supervisor");
    break;
  case kind::aplic:
  case kind::aplic_imsic:
    run_aplic<s_aplic, s_imsic, privilege::supervisor>("supervisor");
    break;
  }
  if (locals.sswi != 0 && local(locals.sswi)) {
    sswi.emplace(local_regs, locals.sswi - local_base);
    swi_checks<sswi, privilege::supervisor>("supervisor IPIs", sswi_lines, sswi_pending, platform::sie_ssie);
  }
  check(wait_for(rtc_hits, 1, 200), "supervisor", "RTC interrupt taken by machine level while S-mode ran");
  finish();
}
