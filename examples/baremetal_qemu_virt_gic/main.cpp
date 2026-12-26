// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file main.cpp
 * @brief Tests `structo::arch::arm::gicv2`/`gicv3` on QEMU's virt board, from whichever world the board starts in.
 *
 * - Without Security (secure=off): the GIC has one Security state; one phase, in the Non-secure world.
 * - With Security (secure=on): a Secure phase at EL3 (AArch64) or in Secure SVC (AArch32, EL3), owning the
 *   grouping; then the Secure side hands the test interrupts to Non-secure Group 1, keeps the Secure physical timer
 *   as a Group 0 interrupt, and drops to the Non-secure world, which runs the same checks through a Non-secure
 *   driver while the Secure timer's FIQ is taken by EL3/Monitor mode underneath it.
 *
 * Each phase: an SGI to self, an SGI through `irqc_ref::send_ipi`, the virtual timer (PPI 27), the PL011's transmit
 * interrupt (SPI 33), a software-pended SPI (40), masking, and the group checks of its world; then split priority
 * drop/deactivation and handing interrupts to a thread (both EOI modes); then a system suspend and a CPU going
 * offline and back (distributor and CPU contexts saved, the state scrambled as power loss would, restored, and the
 * interrupts delivered again). On GICv3 the Non-secure world also enables LPIs and drives them through the ITS
 * (INT commands, a write to `GITS_TRANSLATER`, masking through the configuration table, an ITS context restore).
 * The line storage each driver uses is sized from what `probe()` finds. The result goes to the UART and is the
 * semihosting exit status (0 = pass).
 */

#include "platform.hpp"
#include "runtime.hpp"

#include <structo/arch/arm/gicv2.hpp>
#include <structo/arch/arm/gicv3.hpp>
#include <structo/arch/arm/gicv3_its.hpp>
#include <structo/hw/irqc_ref.hpp>
#include <structo/mmio_space.hpp>

#include <cstdint>
#include <initializer_list>

namespace {

namespace arm = structo::arch::arm;
namespace gic = structo::arch::arm::gic;
using structo::hw::irq_config;
using structo::hw::irq_map_data;
using structo::hw::irq_polarity;
using structo::hw::irq_source;
using structo::hw::irq_trigger;
using structo::hw::irqc_ref;

// QEMU virt.
constexpr std::uintptr_t gic_window = 0x0800'0000;
constexpr std::uint64_t gicd_offset = 0x0;
constexpr std::uint64_t gicc_offset = 0x1'0000; // GICv2
constexpr std::uint64_t gits_offset = 0x8'0000; // GICv3 ITS
constexpr std::uint64_t gicr_offset = 0xA'0000; // GICv3

constexpr std::uint32_t test_sgi = 1;
constexpr std::uint32_t vtimer_ppi = 27;
constexpr std::uint32_t secure_timer_ppi = 29;
constexpr std::uint32_t uart_spi = 33;
constexpr std::uint32_t soft_spi = 40;

constexpr irq_config level{irq_trigger::level, irq_polarity::active_high};
constexpr irq_config edge{irq_trigger::edge, irq_polarity::active_high};

structo::mmio_space_backend window(reinterpret_cast<void *>(gic_window), 0x100'0000);
structo::io_space_ref<structo::device_io_space> regs(window);

using v2 = arm::gicv2<>;
using v3 = arm::gicv3<platform::cpu_interface>;
using its_t = arm::gicv3_its<v3>;
template <typename D> constexpr bool is_v3 = false;
template <> constexpr bool is_v3<v3> = true;

// One driver per world: the Secure phase's stays alive under the Non-secure world for the Secure timer.
v2 secure_v2(regs, gicd_offset, gicc_offset);
v2 non_secure_v2(regs, gicd_offset, gicc_offset);
v3 secure_v3(regs, gicd_offset, gicr_offset, platform::make_cpu_interface(true));
v3 non_secure_v3(regs, gicd_offset, gicr_offset, platform::make_cpu_interface(false));
its_t its(regs, gits_offset, gic_window);

// Storage the drivers are given, carved to what probe() reports.
reloco::array<gic::line, 2048> line_pool;
std::size_t line_pool_used = 0;
reloco::array<arm::gicv3_cpu, 1> secure_cpus{};
reloco::array<arm::gicv3_cpu, 1> non_secure_cpus{};
reloco::array<std::uint64_t, 1> its_targets{}; // One per non_secure_cpus entry.
reloco::array<std::uint32_t, 2048> context_pool{};

// LPI and ITS memory. The MMU is off: the GIC sees the same addresses as the CPU.
alignas(4096) std::uint8_t lpi_properties[8192];
alignas(65536) std::uint8_t lpi_pending[65536];
alignas(65536) std::uint8_t its_commands[4096];
alignas(65536) std::uint8_t its_devices[4096];
alignas(65536) std::uint8_t its_collections[4096];
alignas(256) std::uint8_t its_itt[256];
reloco::array<gic::line, 64> lpi_lines;

template <std::size_t N> gic::dma_buffer dma(std::uint8_t (&bytes)[N]) noexcept {
  return {reloco::span<std::uint8_t>(bytes, N),
          structo::phys_addr<void, structo::dma_bus_space>{
              static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&bytes[0]))}};
}

volatile std::uint32_t sgi_hits = 0;
volatile std::uint32_t vtimer_hits = 0;
volatile std::uint32_t uart_hits = 0;
volatile std::uint32_t soft_hits = 0;
volatile std::uint32_t secure_timer_hits = 0;
volatile std::uint32_t deferred_hits = 0;
volatile std::uint32_t lpi_hits[2] = {0, 0};
volatile std::uint32_t stray = 0;
volatile int failures = 0;
int gic_version = 0;

using dispatch_fn = void (*)() noexcept;
dispatch_fn volatile world_dispatch = nullptr;   // IRQ/FIQ of the world that is running
dispatch_fn volatile monitor_dispatch = nullptr; // FIQ taken by EL3/Monitor from the Non-secure world
void (*volatile mask_secure_timer)() noexcept = nullptr;

template <typename D> void dispatch_with(D &d) noexcept {
  const gic::dispatch_result r = d.dispatch();
  stray = stray + r.unhandled;
}
void dispatch_secure_v2() noexcept { dispatch_with(secure_v2); }
void dispatch_non_secure_v2() noexcept { dispatch_with(non_secure_v2); }
void dispatch_secure_v3() noexcept { dispatch_with(secure_v3); }
void dispatch_non_secure_v3() noexcept { dispatch_with(non_secure_v3); }
void mask_secure_timer_v2() noexcept { (void)secure_v2.set_enabled(secure_timer_ppi, false); }
void mask_secure_timer_v3() noexcept { (void)secure_v3.set_enabled(secure_timer_ppi, false); }

// PL011 at 0x0900'0000: the transmit interrupt, raised by QEMU once a byte has gone out.
constexpr std::uintptr_t uart = 0x0900'0000;
void uart_reg(std::uint32_t offset, std::uint32_t value) noexcept {
  *reinterpret_cast<volatile std::uint32_t *>(uart + offset) = value;
}
constexpr std::uint32_t uart_imsc = 0x38;
constexpr std::uint32_t uart_icr = 0x44;
constexpr std::uint32_t uart_txim = 1u << 5;

void on_sgi(const irq_source &) noexcept { sgi_hits = sgi_hits + 1; }
void on_vtimer(const irq_source &) noexcept {
  platform::vtimer_stop();
  vtimer_hits = vtimer_hits + 1;
}
void on_uart(const irq_source &) noexcept {
  uart_reg(uart_imsc, 0);
  uart_reg(uart_icr, uart_txim);
  uart_hits = uart_hits + 1;
}
void on_soft(const irq_source &) noexcept { soft_hits = soft_hits + 1; }
void on_lpi(const irq_source &s) noexcept { lpi_hits[s.irq() - gic::lpi_base] = lpi_hits[s.irq() - gic::lpi_base] + 1; }
void (*volatile defer_current)() noexcept = nullptr;
void on_deferred(const irq_source &) noexcept {
  defer_current(); // The driver's defer_to_thread(): the thread (here, the test) finishes it.
  deferred_hits = deferred_hits + 1;
}
void on_secure_timer(const irq_source &) noexcept {
  mask_secure_timer(); // The timer keeps its output asserted; masking the PPI is enough (and world-independent).
  secure_timer_hits = secure_timer_hits + 1;
}

/** Waits up to @p ms milliseconds for @p counter to reach @p value. */
/** Counter ticks per millisecond (32-bit arithmetic: AArch32 has no 64-bit divide instruction). */
std::uint32_t ticks_per_ms() noexcept { return static_cast<std::uint32_t>(platform::frequency()) / 1000; }

bool wait_for(const volatile std::uint32_t &counter, std::uint32_t value, std::uint32_t ms = 100) noexcept {
  const std::uint64_t deadline = platform::counter() + std::uint64_t{ticks_per_ms()} * ms;
  while (platform::counter() < deadline)
    if (counter >= value)
      return true;
  return counter >= value;
}
/** Waits @p ms milliseconds and says whether @p counter stayed at @p value. */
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

const irq_source *source_of(irqc_ref pic, std::uint32_t intid) noexcept {
  auto s = pic.map_intr(irq_map_data::from_gsi(intid));
  return s ? &s->get() : nullptr;
}

/** The checks every world runs. */
template <typename D> void run_phase(D &d, const char *phase, bool secure_world) noexcept {
  irqc_ref pic(d);
  sgi_hits = vtimer_hits = uart_hits = soft_hits = 0;
  platform::enable_interrupts();

  auto caps = pic.capabilities();
  check(caps && caps->max_sources == 288, phase, "capabilities report the 288 lines probed");

  const irq_source *sgi = source_of(pic, test_sgi);
  const irq_source *vtimer = source_of(pic, vtimer_ppi);
  const irq_source *uart_src = source_of(pic, uart_spi);
  const irq_source *soft = source_of(pic, soft_spi);
  check(sgi && vtimer && uart_src && soft, phase, "map_intr finds SGI 1, PPI 27, SPI 33, SPI 40");
  if (!(sgi && vtimer && uart_src && soft))
    return;

  check(static_cast<bool>(pic.setup_intr(*sgi, edge, on_sgi)), phase, "setup SGI 1");
  check(static_cast<bool>(d.send_sgi_to_self(test_sgi)) && wait_for(sgi_hits, 1), phase, "SGI to self");
  const std::uint64_t self = 1;
  check(static_cast<bool>(pic.send_ipi(reloco::span<const std::uint64_t>(&self, 1), d.own_group(), test_sgi)) &&
            wait_for(sgi_hits, 2),
        phase, "SGI through irqc_ref::send_ipi");

  check(static_cast<bool>(pic.setup_intr(*vtimer, level, on_vtimer)), phase, "setup virtual timer PPI 27");
  platform::vtimer_start(ticks_per_ms());
  check(wait_for(vtimer_hits, 1), phase, "virtual timer interrupt");

  check(static_cast<bool>(pic.setup_intr(*uart_src, level, on_uart)), phase, "setup PL011 SPI 33");
  uart_reg(uart_imsc, uart_txim);
  rt::print("  .");
  check(wait_for(uart_hits, 1), phase, "PL011 transmit interrupt (a real SPI)");

  check(static_cast<bool>(pic.setup_intr(*soft, edge, on_soft)), phase, "setup SPI 40 (edge)");
  check(static_cast<bool>(d.set_pending(soft_spi, true)) && wait_for(soft_hits, 1), phase, "software-pended SPI 40");
  check(static_cast<bool>(pic.disable_intr(*soft)) && static_cast<bool>(d.set_pending(soft_spi, true)) &&
            stays(soft_hits, 1),
        phase, "masked SPI 40 stays quiet");
  check(static_cast<bool>(pic.enable_intr(*soft)) && wait_for(soft_hits, 2), phase,
        "unmasking delivers the pending SPI 40");

  if (d.two_security_states() && secure_world) {
    check(static_cast<bool>(pic.assign_security_domain(*soft, gic::group1_non_secure)) &&
              static_cast<bool>(d.set_pending(soft_spi, true)) && stays(soft_hits, 2),
          phase, "SPI 40 handed to Non-secure Group 1 does not reach the Secure world");
    auto g = d.group(soft_spi);
    check(g && *g == gic::group1_non_secure, phase, "SPI 40 reads back as Non-secure Group 1");
    (void)d.set_pending(soft_spi, false);
    check(static_cast<bool>(pic.assign_security_domain(*soft, d.own_group())), phase, "SPI 40 claimed back");
  } else if (d.two_security_states()) {
    auto r = pic.assign_security_domain(*soft, gic::group0);
    check(!r && r.error() == reloco::error::permission_denied, phase,
          "the Non-secure world cannot move an interrupt to Group 0");
  }

  for (const irq_source *s : {sgi, vtimer, uart_src, soft})
    (void)pic.teardown_intr(*s);
  check(stray == 0, phase, "no interrupt without a handler");
}

/** The Secure side's hand-over: test interrupts to Non-secure Group 1, the Secure timer armed as Group 0. */
template <typename D> void hand_over(D &d, dispatch_fn dispatch, void (*mask)() noexcept) noexcept {
  for (std::uint32_t intid : {test_sgi, vtimer_ppi, uart_spi, soft_spi}) {
    (void)d.set_group(intid, gic::group1_non_secure);
    (void)d.set_priority(intid, d.default_priority(gic::group1_non_secure));
  }
  irqc_ref pic(d);
  const irq_source *timer = source_of(pic, secure_timer_ppi);
  monitor_dispatch = dispatch;
  mask_secure_timer = mask;
  const bool ok = timer && pic.setup_intr(*timer, level, on_secure_timer);
  check(ok, "secure", "Secure timer PPI 29 set up as a Secure interrupt");
  const auto group = d.group(secure_timer_ppi);
  check(group && *group == gic::group0, "secure", "Secure timer PPI 29 is Group 0");
  platform::secure_timer_start(20 * ticks_per_ms());
}

/** Line storage for one driver, sized from what @p info reports; kept across re-initializations. */
reloco::span<gic::line> lines_for(reloco::span<gic::line> &kept, std::size_t slots) noexcept {
  if (kept.size() == 0 && line_pool_used + slots <= line_pool.size()) {
    kept = reloco::span<gic::line>(line_pool.data(), line_pool.size()).subspan(line_pool_used, slots);
    line_pool_used += slots;
  }
  return kept;
}
reloco::span<gic::line> secure_lines, non_secure_lines;

reloco::result<void> try_init(v2 &d, const gic::config &cfg) noexcept {
  RELOCO_ASSIGN_OR_RETURN(const arm::gicv2_info info, d.probe());
  return d.try_init(cfg, lines_for(&d == &secure_v2 ? secure_lines : non_secure_lines, info.lines));
}
reloco::result<void> try_init(v3 &d, const gic::config &cfg) noexcept {
  RELOCO_ASSIGN_OR_RETURN(const arm::gicv3_info info, d.probe());
  const bool s = &d == &secure_v3;
  auto &cpus = s ? secure_cpus : non_secure_cpus;
  return d.try_init(cfg, {lines_for(s ? secure_lines : non_secure_lines, info.line_slots()),
                          reloco::span<arm::gicv3_cpu>(cpus.data(), cpus.size())});
}

void print_error(reloco::error e) noexcept {
  rt::print("    error: ");
  rt::print(reloco::error_name(e));
  rt::print("\n");
}

template <typename D> bool init(D &d, gic::world w, const char *phase, bool split_eoi = false) noexcept {
  gic::config cfg;
  cfg.security = w;
  cfg.split_eoi = split_eoi;
  auto r = try_init(d, cfg);
  check(static_cast<bool>(r), phase, split_eoi ? "try_init with split EOI" : "try_init");
  if (!r) {
    print_error(r.error());
    return false;
  }
  if (!split_eoi)
    rt::print(d.two_security_states() ? "    GIC with two Security states\n" : "    GIC with one Security state\n");
  return true;
}

template <typename D> D *deferring = nullptr;
template <typename D> void defer_with() noexcept { deferring<D>->defer_to_thread(); }

/** Ending interrupts in two steps, and handing them to a thread, in both EOI modes. */
template <typename D> void run_eoi_phase(D &d, gic::world w, const char *phase) noexcept {
  deferring<D> = &d;
  defer_current = defer_with<D>;
  for (const bool split : {true, false}) {
    if (!init(d, w, phase, split))
      return;
    irqc_ref pic(d);
    const irq_source *soft = source_of(pic, soft_spi);
    if (soft == nullptr)
      return;
    soft_hits = deferred_hits = 0;
    if (split) {
      check(static_cast<bool>(pic.setup_intr(*soft, edge, on_soft)) &&
                static_cast<bool>(d.set_pending(soft_spi, true)) && wait_for(soft_hits, 1) &&
                static_cast<bool>(d.set_pending(soft_spi, true)) && wait_for(soft_hits, 2),
            phase, "split EOI: GICC_DIR/ICC_DIR deactivates (SPI 40 taken twice)");
      (void)pic.teardown_intr(*soft);
    }
    check(static_cast<bool>(pic.setup_intr(*soft, edge, on_deferred)) &&
              static_cast<bool>(d.set_pending(soft_spi, true)) && wait_for(deferred_hits, 1),
          phase, split ? "split EOI: SPI 40 deferred to a thread" : "SPI 40 deferred to a thread");
    const auto still_enabled = d.enabled(soft_spi);
    const auto still_active = d.active(soft_spi);
    if (split)
      check(still_active && *still_active && still_enabled && *still_enabled, phase,
            "split EOI: deferred SPI 40 stays active, not masked");
    else
      check(still_enabled && !*still_enabled, phase, "deferred SPI 40 is masked until its thread finishes");
    check(static_cast<bool>(d.set_pending(soft_spi, true)) && stays(deferred_hits, 1), phase,
          "deferred SPI 40 does not fire again meanwhile");
    check(static_cast<bool>(pic.post_ithread(*soft)) && wait_for(deferred_hits, 2), phase,
          "post_ithread completes it and the pending SPI 40 is taken");
    (void)pic.post_ithread(*soft);
    (void)pic.teardown_intr(*soft);
  }
}

/** A system suspend and this CPU going offline: save, lose the state, restore, and the interrupts still work. */
template <typename D> void run_context_phase(D &d, const char *phase, bool may_sleep) noexcept {
  irqc_ref pic(d);
  const irq_source *soft = source_of(pic, soft_spi);
  const irq_source *vtimer = source_of(pic, vtimer_ppi);
  if (soft == nullptr || vtimer == nullptr)
    return;
  soft_hits = vtimer_hits = 0;
  (void)pic.setup_intr(*soft, edge, on_soft);
  (void)pic.setup_intr(*vtimer, level, on_vtimer);
  (void)d.set_priority(soft_spi, 0x60);
  (void)d.set_priority(vtimer_ppi, 0x70);
  const auto soft_priority = d.priority(soft_spi);
  const auto vtimer_priority = d.priority(vtimer_ppi);

  std::size_t cpu_words = 0;
  if constexpr (!is_v3<D>)
    cpu_words = D::cpu_context_words;
  else
    cpu_words = d.cpu_context_words();
  const std::size_t dist_words = d.distributor_context_words();
  check(dist_words + cpu_words <= context_pool.size(), phase, "context sizes from what was probed fit the pool");
  if (dist_words + cpu_words > context_pool.size())
    return;
  const reloco::span<std::uint32_t> all(context_pool.data(), context_pool.size());
  const reloco::span<std::uint32_t> dist = all.subspan(0, dist_words);
  const reloco::span<std::uint32_t> cpu = all.subspan(dist_words, cpu_words);

  platform::disable_interrupts();
  bool ok = static_cast<bool>(d.save_distributor(dist)) && static_cast<bool>(d.save_cpu(cpu)) &&
            static_cast<bool>(d.try_disable_cpu());
  if constexpr (is_v3<D>) {
    const auto slept = d.try_sleep_cpu();
    check(may_sleep ? static_cast<bool>(slept) : (!slept && slept.error() == reloco::error::permission_denied), phase,
          may_sleep ? "redistributor put to sleep" : "redistributor sleep is the Secure world's");
  }
  // What power loss would do to what this world can see.
  for (std::uint32_t intid : {soft_spi, vtimer_ppi}) {
    (void)d.set_enabled(intid, false);
    (void)d.set_priority(intid, 0xF0);
  }
  (void)d.set_trigger(soft_spi, level);
  ok = ok && static_cast<bool>(d.restore_distributor(dist)) && static_cast<bool>(d.restore_cpu(cpu));
  platform::enable_interrupts();
  check(ok, phase, "distributor and CPU contexts saved and restored");
  const auto soft_after = d.priority(soft_spi);
  const auto vtimer_after = d.priority(vtimer_ppi);
  check(soft_priority && soft_after && *soft_after == *soft_priority && vtimer_priority && vtimer_after &&
            *vtimer_after == *vtimer_priority,
        phase, "priorities restored");
  check(static_cast<bool>(d.set_pending(soft_spi, true)) && wait_for(soft_hits, 1) &&
            static_cast<bool>(d.set_pending(soft_spi, true)) && wait_for(soft_hits, 2),
        phase, "SPI 40 enabled and edge-triggered again after restore");
  platform::vtimer_start(ticks_per_ms());
  check(wait_for(vtimer_hits, 1), phase, "virtual timer PPI 27 delivered after restore");
  (void)pic.teardown_intr(*soft);
  (void)pic.teardown_intr(*vtimer);
}

/** LPIs and the ITS (GICv3, Non-secure world). */
void run_lpi_phase(v3 &d, const char *phase) noexcept {
  auto info = d.probe();
  if (!info || !info->lpis) {
    rt::print("    no LPIs\n");
    return;
  }
  auto r = d.try_init_lpis({reloco::span<gic::line>(lpi_lines.data(), lpi_lines.size()), dma(lpi_properties)},
                           dma(lpi_pending));
  check(static_cast<bool>(r), phase, "LPIs enabled (configuration and pending tables)");
  if (!r)
    return print_error(r.error());
  auto its_info = its.probe();
  check(static_cast<bool>(its_info), phase, "ITS found");
  if (!its_info)
    return;
  r = its.try_init(non_secure_v3, {dma(its_commands), dma(its_devices), dma(its_collections),
                                   reloco::span<std::uint64_t>(its_targets.data(), its_targets.size())});
  check(static_cast<bool>(r), phase, "ITS tables, command queue and collection set up");
  if (!r)
    return print_error(r.error());

  irqc_ref pic(d);
  auto lpi0 = pic.map_intr(irq_map_data::from_msi(0));
  auto lpi1 = pic.map_intr(irq_map_data::from_msi(1));
  check(lpi0 && lpi1 && lpi0->get().irq() == gic::lpi_base, phase, "MSI vectors 0 and 1 map to LPIs 8192, 8193");
  if (!lpi0 || !lpi1)
    return;
  lpi_hits[0] = lpi_hits[1] = 0;
  check(static_cast<bool>(pic.setup_intr(*lpi0, edge, on_lpi)) &&
            static_cast<bool>(pic.setup_intr(*lpi1, edge, on_lpi)),
        phase, "LPIs set up");
  check(static_cast<bool>(its.map_device(0, 2, dma(its_itt))) &&
            static_cast<bool>(its.map_event(0, 0, gic::lpi_base, 0)) &&
            static_cast<bool>(its.map_event(0, 1, gic::lpi_base + 1, 0)),
        phase, "device 0 events 0, 1 mapped (MAPD, MAPTI)");
  check(static_cast<bool>(its.trigger(0, 0)) && wait_for(lpi_hits[0], 1), phase, "INT command raises LPI 8192");
  *reinterpret_cast<volatile std::uint32_t *>(static_cast<std::uintptr_t>(its.doorbell())) = 1;
  check(wait_for(lpi_hits[1], 1), phase, "a write of EventID 1 to GITS_TRANSLATER raises LPI 8193");
  check(static_cast<bool>(pic.disable_intr(*lpi0)) && static_cast<bool>(its.trigger(0, 0)) && stays(lpi_hits[0], 1),
        phase, "masked LPI 8192 (configuration table, INVALL) stays quiet");
  check(static_cast<bool>(pic.enable_intr(*lpi0)) && wait_for(lpi_hits[0], 2), phase,
        "unmasking delivers the pending LPI 8192");

  arm::gicv3_its_context ctx;
  check(static_cast<bool>(its.save(ctx)) && static_cast<bool>(its.restore(ctx)) &&
            static_cast<bool>(its.trigger(0, 1)) && wait_for(lpi_hits[1], 2),
        phase, "ITS context saved, restored, and the queue runs again");
  (void)its.unmap_event(0, 0);
  (void)its.unmap_event(0, 1);
  (void)its.unmap_device(0);
  (void)pic.teardown_intr(*lpi0);
  (void)pic.teardown_intr(*lpi1);
  check(stray == 0, phase, "no LPI without a handler");
}

/** Everything one world runs on @p d. */
template <typename D> void run_world(D &d, gic::world w, const char *phase, bool secure_world) noexcept {
  if (!init(d, w, phase))
    return;
  run_phase(d, phase, secure_world);
  run_eoi_phase(d, w, phase);
  if (!init(d, w, phase))
    return;
  run_context_phase(d, phase, secure_world || !d.two_security_states());
  if constexpr (is_v3<D>)
    if (!secure_world)
      run_lpi_phase(d, phase);
}

[[noreturn]] void finish() noexcept {
  platform::disable_interrupts();
  rt::print(failures == 0 ? "ALL PASSED\n" : "FAILED\n");
  platform::exit(failures);
}

int detect_gic_version() noexcept {
  const auto pidr2 = [](std::uint32_t offset) {
    return *reinterpret_cast<volatile std::uint32_t *>(gic_window + offset);
  };
  const std::uint32_t v2rev = gic::gicd::arch_rev(pidr2(gic::gicd::pidr2_v2));
  if (v2rev == 1 || v2rev == 2)
    return 2;
  const std::uint32_t v3rev = gic::gicd::arch_rev(pidr2(gic::gicd::pidr2_v3));
  return (v3rev == 3 || v3rev == 4) ? 3 : 0;
}

alignas(16) unsigned char non_secure_stack[16384];

} // namespace

extern "C" void drop_to_non_secure(void (*entry)(), void *stack_top);
extern "C" void non_secure_entry();

extern "C" void gic_test_interrupt(int kind) {
  const dispatch_fn fn = kind == 2 ? monitor_dispatch : world_dispatch;
  if (fn != nullptr)
    fn();
}

extern "C" void test_main() {
  rt::print("\nstructo GIC test (" STRUCTO_TEST_ARCH ")\n");
  gic_version = detect_gic_version();
  const bool secure = platform::booted_secure();
  rt::print(gic_version == 2 ? "  GICv2" : gic_version == 3 ? "  GICv3" : "  no GIC");
  rt::print(secure ? ", booted in the Secure world\n" : ", booted in the Non-secure world\n");
  if (gic_version == 0) {
    failures = 1;
    finish();
  }

  const gic::world w = secure ? gic::world::secure : gic::world::non_secure;
  const char *phase = secure ? "secure" : "non-secure";
  if (gic_version == 2) {
    world_dispatch = secure ? dispatch_secure_v2 : dispatch_non_secure_v2;
    run_world(secure ? secure_v2 : non_secure_v2, w, phase, secure);
  } else {
    world_dispatch = secure ? dispatch_secure_v3 : dispatch_non_secure_v3;
    run_world(secure ? secure_v3 : non_secure_v3, w, phase, secure);
  }
  if (!secure || failures != 0)
    finish();

  platform::disable_interrupts();
  if (gic_version == 2)
    hand_over(secure_v2, dispatch_secure_v2, mask_secure_timer_v2);
  else
    hand_over(secure_v3, dispatch_secure_v3, mask_secure_timer_v3);
  rt::print("  -> Non-secure world\n");
  drop_to_non_secure(non_secure_entry, non_secure_stack + sizeof(non_secure_stack));
}

extern "C" void test_non_secure_main() {
  rt::print("  in the Non-secure world\n");
  if (gic_version == 2) {
    world_dispatch = dispatch_non_secure_v2;
    run_world(non_secure_v2, gic::world::non_secure, "non-secure", false);
  } else {
    world_dispatch = dispatch_non_secure_v3;
    run_world(non_secure_v3, gic::world::non_secure, "non-secure", false);
  }
  check(wait_for(secure_timer_hits, 1, 200), "non-secure",
        "Secure timer FIQ taken by the Secure world while the Non-secure world ran");
  finish();
}
