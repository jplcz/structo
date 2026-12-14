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
 * it. The result goes to the UART and is QEMU's exit status (0 = pass).
 */

#include "platform.hpp"
#include "runtime.hpp"

#include <structo/arch/riscv/aplic.hpp>
#include <structo/arch/riscv/imsic.hpp>
#include <structo/arch/riscv/imsic_csr.hpp>
#include <structo/arch/riscv/plic.hpp>
#include <structo/hw/irqc_ref.hpp>
#include <structo/mmio_space.hpp>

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

structo::mmio_space_backend chip_window(reinterpret_cast<void *>(chip_base), 0x200'0000);
structo::io_space_ref<structo::device_io_space> chip_regs(chip_window);
structo::mmio_space_backend imsic_m_window(reinterpret_cast<void *>(imsic_m_base), 0x1000);
structo::io_space_ref<structo::device_io_space> imsic_m_regs(imsic_m_window);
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

void on_uart(irq_source &) noexcept {
  if (uart_defers)
    defer_current(); // Left asserted: the thread quiets the device.
  else
    platform::uart_reg(platform::uart_ier) = 0;
  uart_hits = uart_hits + 1;
}
void on_rtc(irq_source &) noexcept {
  platform::rtc_clear();
  rtc_hits = rtc_hits + 1;
}
void on_soft(irq_source &) noexcept { soft_hits = soft_hits + 1; }
void on_deferred(irq_source &) noexcept {
  defer_current();
  deferred_hits = deferred_hits + 1;
}
void on_ipi(irq_source &) noexcept { ipi_hits = ipi_hits + 1; }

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

template <typename D> irq_source *source_of(D &d, std::uint32_t id) noexcept {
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
  irq_source *uart = source_of(d, uart_source);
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
  irq_source *rtc = source_of(d, rtc_source);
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
  irq_source *uart = source_of(D, uart_source);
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
    irq_source *src = source_of(d, s);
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
  irq_source *rtc = source_of(d, rtc_source);
  check(rtc != nullptr && static_cast<bool>(pic.setup_intr(*rtc, level, on_rtc)), "machine",
        "RTC kept at machine level");
  delegate_rest(d);
  rtc_hits = 0;
  platform::rtc_alarm_in(20);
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
  const dispatch_fn fn = from_supervisor == 0 && code == 11  ? m_dispatch
                         : from_supervisor != 0 && code == 9 ? s_dispatch
                                                             : nullptr;
  if (fn != nullptr)
    fn();
  else
    stray = stray + 1;
}

extern "C" void test_main() {
  rt::print("\nstructo RISC-V interrupt controller test (" STRUCTO_TEST_ARCH ")\n");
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
  check(wait_for(rtc_hits, 1, 200), "supervisor", "RTC interrupt taken by machine level while S-mode ran");
  finish();
}
