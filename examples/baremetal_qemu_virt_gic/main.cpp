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
 * interrupt (SPI 33), a software-pended SPI (40), masking, and the group checks of its world. The result goes to
 * the UART and is the semihosting exit status (0 = pass).
 */

#include "platform.hpp"
#include "runtime.hpp"

#include <structo/arch/arm/gicv2.hpp>
#include <structo/arch/arm/gicv3.hpp>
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
constexpr std::uint64_t gicr_offset = 0xA'0000; // GICv3
constexpr std::uint32_t lines = 288;

constexpr std::uint32_t test_sgi = 1;
constexpr std::uint32_t vtimer_ppi = 27;
constexpr std::uint32_t secure_timer_ppi = 29;
constexpr std::uint32_t uart_spi = 33;
constexpr std::uint32_t soft_spi = 40;

constexpr irq_config level{irq_trigger::level, irq_polarity::active_high};
constexpr irq_config edge{irq_trigger::edge, irq_polarity::active_high};

structo::mmio_space_backend window(reinterpret_cast<void *>(gic_window), 0x100'0000);
structo::io_space_ref<structo::device_io_space> regs(window);

using v2 = arm::gicv2<lines>;
using v3 = arm::gicv3<platform::cpu_interface, lines, 1>;

// One driver per world: the Secure phase's stays alive under the Non-secure world for the Secure timer.
v2 secure_v2(regs, gicd_offset, gicc_offset);
v2 non_secure_v2(regs, gicd_offset, gicc_offset);
v3 secure_v3(regs, gicd_offset, gicr_offset, platform::make_cpu_interface(true));
v3 non_secure_v3(regs, gicd_offset, gicr_offset, platform::make_cpu_interface(false));

volatile std::uint32_t sgi_hits = 0;
volatile std::uint32_t vtimer_hits = 0;
volatile std::uint32_t uart_hits = 0;
volatile std::uint32_t soft_hits = 0;
volatile std::uint32_t secure_timer_hits = 0;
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

void on_sgi(irq_source &) noexcept { sgi_hits = sgi_hits + 1; }
void on_vtimer(irq_source &) noexcept {
  platform::vtimer_stop();
  vtimer_hits = vtimer_hits + 1;
}
void on_uart(irq_source &) noexcept {
  uart_reg(uart_imsc, 0);
  uart_reg(uart_icr, uart_txim);
  uart_hits = uart_hits + 1;
}
void on_soft(irq_source &) noexcept { soft_hits = soft_hits + 1; }
void on_secure_timer(irq_source &) noexcept {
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

irq_source *source_of(irqc_ref pic, std::uint32_t intid) noexcept {
  auto s = pic.map_intr(irq_map_data::from_gsi(intid));
  return s ? &s->get() : nullptr;
}

/** The checks every world runs. */
template <typename D> void run_phase(D &d, const char *phase, bool secure_world) noexcept {
  irqc_ref pic(d);
  sgi_hits = vtimer_hits = uart_hits = soft_hits = 0;
  platform::enable_interrupts();

  auto caps = pic.capabilities();
  check(caps && caps->max_sources == lines, phase, "capabilities report 288 sources");

  irq_source *sgi = source_of(pic, test_sgi);
  irq_source *vtimer = source_of(pic, vtimer_ppi);
  irq_source *uart_src = source_of(pic, uart_spi);
  irq_source *soft = source_of(pic, soft_spi);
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

  for (irq_source *s : {sgi, vtimer, uart_src, soft})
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
  irq_source *timer = source_of(pic, secure_timer_ppi);
  monitor_dispatch = dispatch;
  mask_secure_timer = mask;
  const bool ok = timer && pic.setup_intr(*timer, level, on_secure_timer);
  check(ok, "secure", "Secure timer PPI 29 set up as a Secure interrupt");
  const auto group = d.group(secure_timer_ppi);
  check(group && *group == gic::group0, "secure", "Secure timer PPI 29 is Group 0");
  platform::secure_timer_start(20 * ticks_per_ms());
}

template <typename D> bool init(D &d, gic::world w, const char *phase) noexcept {
  gic::config cfg;
  cfg.security = w;
  auto r = d.try_init(cfg);
  check(static_cast<bool>(r), phase, "try_init");
  if (!r) {
    rt::print("    error: ");
    rt::print(reloco::error_name(r.error()));
    rt::print("\n");
    return false;
  }
  rt::print(d.two_security_states() ? "    GIC with two Security states\n" : "    GIC with one Security state\n");
  return true;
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
    v2 &d = secure ? secure_v2 : non_secure_v2;
    if (init(d, w, phase))
      run_phase(d, phase, secure);
  } else {
    world_dispatch = secure ? dispatch_secure_v3 : dispatch_non_secure_v3;
    v3 &d = secure ? secure_v3 : non_secure_v3;
    if (init(d, w, phase))
      run_phase(d, phase, secure);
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
    if (init(non_secure_v2, gic::world::non_secure, "non-secure"))
      run_phase(non_secure_v2, "non-secure", false);
  } else {
    world_dispatch = dispatch_non_secure_v3;
    if (init(non_secure_v3, gic::world::non_secure, "non-secure"))
      run_phase(non_secure_v3, "non-secure", false);
  }
  check(wait_for(secure_timer_hits, 1, 200), "non-secure",
        "Secure timer FIQ taken by the Secure world while the Non-secure world ran");
  finish();
}
