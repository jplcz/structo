// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file main.cpp
 * @brief Tests `structo::arch::arm::generic_timer` (with the AArch64 or AArch32 register policies), `generic_counter`
 * and `generic_timer_control` on QEMU's virt board, at every exception level the board starts above, going down:
 *
 * - **EL3** (AArch64 EL3, or AArch32 Secure SVC with EL3 in AArch32): the frequency in `CNTFRQ`; the Secure physical
 *   timer through `timer_ref`, by its Group 0 interrupt (PPI 29); the EL1 and EL2 physical timers, polled (AArch64);
 *   who may not use what.
 * - **Secure EL1** (AArch64): the Secure physical timer traps to EL3 until EL3 sets `SCR_EL3.ST` (asked for by an
 *   SMC); then it and the EL1 timers, polled; no EL2 timer.
 * - **EL2** (Non-secure; Hyp mode on AArch32): the EL2 physical timer (PPI 26) and, with FEAT_VHE, the EL2 virtual
 *   timer (PPI 28) by interrupt, with a virtual offset set (`CNTVOFF`) and the EL1 physical timer withheld from EL1
 *   (`CNTHCTL`).
 * - **EL1** (Non-secure): no EL2 timer; the virtual count is the physical count minus EL2's offset; the EL1 physical
 *   timer traps to EL2 until EL2 allows it (asked for by an HVC); then the EL1 physical (PPI 30) and virtual
 *   (PPI 27) timers by interrupt and polled; what EL0 may use (`CNTKCTL`); and that the Secure timer EL3 armed on
 *   its way down was taken by EL3 underneath.
 *
 * Each timer by interrupt: a one-shot that fires once and not early, a periodic one, and the CPU going down and back
 * (context saved, the timer disabled, a deadline passing, restored: it fires at once). Interrupts go through the
 * GICv3 driver. The result goes to the UART and is the semihosting exit status (0 = pass).
 */

#include "platform.hpp"
#include "runtime.hpp"

#include <structo/arch/arm/generic_timer.hpp>
#include <structo/arch/arm/gicv3.hpp>
#include <structo/hw/clock_ref.hpp>
#include <structo/hw/irqc_ref.hpp>
#include <structo/hw/time_source_ref.hpp>
#include <structo/hw/timer_ref.hpp>
#include <structo/mmio_space.hpp>

#include <cstdint>
#include <initializer_list>

namespace {

namespace arm = structo::arch::arm;
namespace gic = structo::arch::arm::gic;
namespace regs = platform::regs;
using reloco::duration;
using structo::hw::irq_map_data;
using structo::hw::irq_source;
using structo::hw::irqc_ref;
using structo::hw::timer_ref;

// ============================================================================
// Reporting and waiting
// ============================================================================

volatile int failures = 0;
volatile std::uint32_t stray = 0;
volatile std::uint32_t traps = 0;

void check(bool ok, const char *phase, const char *what, const char *detail = nullptr) noexcept {
  rt::print(ok ? "  PASS " : "  FAIL ");
  rt::print(phase);
  rt::print(": ");
  rt::print(what);
  if (detail != nullptr) {
    rt::print(": ");
    rt::print(detail);
  }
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

bool wait_for(const volatile std::uint32_t &counter, std::uint32_t value, std::uint32_t ms = 100) noexcept {
  const std::uint64_t deadline = platform::counter() + platform::ticks_per_ms() * ms;
  while (platform::counter() < deadline)
    if (counter >= value)
      return true;
  return counter >= value;
}
bool stays(const volatile std::uint32_t &counter, std::uint32_t value, std::uint32_t ms = 10) noexcept {
  (void)wait_for(counter, value + 1, ms);
  return counter == value;
}

[[noreturn]] void finish() noexcept {
  platform::disable_interrupts();
  rt::print(failures == 0 ? "ALL PASSED\n" : "FAILED\n");
  platform::exit(failures);
}

// ============================================================================
// The GIC (v3): a Secure driver at EL3, a Non-secure one at EL2 and EL1
// ============================================================================

constexpr std::uintptr_t gic_window = 0x0800'0000;
structo::mmio_space_backend window(reinterpret_cast<void *>(gic_window), 0x100'0000);
structo::io_space_ref<structo::device_io_space> gic_regs(window);

using v3 = arm::gicv3<platform::cpu_interface>;
v3 secure_gic(gic_regs, 0x0, 0xA'0000, platform::make_cpu_interface(true));
v3 non_secure_gic(gic_regs, 0x0, 0xA'0000, platform::make_cpu_interface(false));

reloco::array<gic::line, 1024> line_pool;
std::size_t line_pool_used = 0;
reloco::span<gic::line> secure_lines, non_secure_lines;
reloco::array<arm::gicv3_cpu, 1> secure_cpus{};
reloco::array<arm::gicv3_cpu, 1> non_secure_cpus{};

bool gic_init(v3 &d, gic::world w, const char *phase) noexcept {
  const auto info = d.probe();
  if (!ok_or_report(info, phase, "GIC probe"))
    return false;
  const bool s = &d == &secure_gic;
  reloco::span<gic::line> &kept = s ? secure_lines : non_secure_lines;
  if (kept.size() == 0 && line_pool_used + info->line_slots() <= line_pool.size()) {
    kept = reloco::span<gic::line>(line_pool.data(), line_pool.size()).subspan(line_pool_used, info->line_slots());
    line_pool_used += info->line_slots();
  }
  auto &cpus = s ? secure_cpus : non_secure_cpus;
  gic::config cfg;
  cfg.security = w;
  return ok_or_report(d.try_init(cfg, {kept, reloco::span<arm::gicv3_cpu>(cpus.data(), cpus.size())}), phase,
                      "GIC try_init");
}

using dispatch_fn = void (*)() noexcept;
dispatch_fn volatile level_dispatch = nullptr;   // IRQ/FIQ taken at the running level
dispatch_fn volatile monitor_dispatch = nullptr; // FIQ taken by EL3/Monitor from a lower level
void dispatch_secure() noexcept { stray = stray + secure_gic.dispatch().unhandled; }
void dispatch_non_secure() noexcept { stray = stray + non_secure_gic.dispatch().unhandled; }

// ============================================================================
// Timers: one driver per timer and level
// ============================================================================

/** The driver of timer @p Regs at level @p Level (a timer's state is the driver's; each level keeps its own). */
template <typename Regs, int Level> arm::generic_timer<Regs> timer_at;
template <auto &T> volatile std::uint32_t hits = 0;
template <auto &T> void on_expiry() noexcept { hits<T> = hits<T> + 1; }
template <auto &T> void on_ppi(const irq_source &) noexcept {
  if (!T.handle_interrupt())
    stray = stray + 1;
}

using control_t = arm::generic_timer_control<regs::generic_timer_control_regs>;
std::uint64_t virtual_offset = 0; // What EL2 set.
bool came_through_el2 = false;
bool booted_secure = false;

template <auto &T> bool init_timer(const char *phase, const char *name) noexcept {
  const auto r = T.try_init();
  check(static_cast<bool>(r), phase, name, "try_init");
  if (!r) {
    rt::print("    error: ");
    rt::print(reloco::error_name(r.error()));
    rt::print("\n");
  }
  return static_cast<bool>(r);
}

template <auto &T> void refused(const char *phase, const char *name) noexcept {
  const auto r = T.try_init();
  check(!r && r.error() == reloco::error::permission_denied, phase, name, "refused at this level (permission_denied)");
}

/** @p T through `timer_ref`, by its interrupt through @p g. */
template <auto &T> void interrupt_checks(v3 &g, const char *phase, const char *name) noexcept {
  if (!init_timer<T>(phase, name))
    return;
  irqc_ref pic(g);
  auto src = pic.map_intr(irq_map_data::from_gsi(T.interrupt()));
  if (!src || !pic.setup_intr(*src, T.interrupt_config(), on_ppi<T>))
    return check(false, phase, name, "PPI set up");
  timer_ref t(T);
  (void)t.set_callback(on_expiry<T>);

  hits<T> = 0;
  const bool started = static_cast<bool>(t.start(duration::from_millis(3)));
  check(started && stays(hits<T>, 0, 1) && wait_for(hits<T>, 1, 50), phase, name,
        "one-shot: its interrupt calls back, not early");
  const auto active = t.is_active();
  check(active && !*active && static_cast<bool>(t.try_wait()) && stays(hits<T>, 1, 5), phase, name,
        "one-shot: fired once, then inactive");

  hits<T> = 0;
  check(static_cast<bool>(t.start_periodic(duration::from_millis(1))) && wait_for(hits<T>, 5, 50), phase, name,
        "periodic 1 ms: five expiries");
  (void)t.cancel();
  const std::uint32_t n = hits<T>;
  check(stays(hits<T>, n, 5), phase, name, "cancel stops it");

  // The CPU going down and back.
  hits<T> = 0;
  reloco::array<std::uint32_t, T.context_words()> ctx{};
  const reloco::span<std::uint32_t> words(ctx.data(), ctx.size());
  bool ok = static_cast<bool>(t.start(duration::from_millis(2))) && static_cast<bool>(T.save(words)) &&
            static_cast<bool>(T.try_disable());
  check(ok && stays(hits<T>, 0, 5), phase, name, "disabled for a CPU going down: quiet past its deadline");
  check(static_cast<bool>(T.restore(reloco::span<const std::uint32_t>(ctx.data(), ctx.size()))) &&
            wait_for(hits<T>, 1, 5),
        phase, name, "restored: the deadline that passed fires at once");
  (void)pic.teardown_intr(*src);
}

/** @p T through `timer_ref`, polled with its interrupt masked. */
template <auto &T> void polled_checks(const char *phase, const char *name) noexcept {
  if (!init_timer<T>(phase, name))
    return;
  timer_ref t(T);
  (void)t.set_callback(on_expiry<T>);
  (void)T.set_polled(true);
  hits<T> = 0;
  check(static_cast<bool>(t.start(duration::from_millis(1))) && static_cast<bool>(t.wait(50'000'000)) && hits<T> == 1,
        phase, name, "polled one-shot: wait() sees it expire");
  (void)t.start(duration::from_millis(10));
  const auto left = t.remaining();
  check(left && *left <= duration::from_millis(10) && *left > duration::from_millis(5), phase, name,
        "remaining() counts down");
  (void)t.cancel();
  (void)T.set_polled(false);
}

/** The counter as `time_source_ref` and `clock_ref`; with @p physical, the virtual count against it. */
void counter_checks(const char *phase, bool physical) noexcept {
  arm::generic_counter<regs::virtual_counter> virt;
  if (!ok_or_report(virt.try_init(), phase, "virtual counter try_init"))
    return;
  structo::hw::time_source_ref source(virt);
  structo::hw::clock_ref clock(virt);
  const auto a = source.try_now();
  const auto b = clock.read();
  const auto hz = clock.frequency_hz();
  check(a && b && a->raw() <= b->raw() && hz && *hz == platform::frequency(), phase,
        "virtual counter as time_source_ref and clock_ref, at CNTFRQ");
  if (!physical)
    return;
  arm::generic_counter<regs::physical_counter> phys;
  if (!ok_or_report(phys.try_init(), phase, "physical counter try_init"))
    return;
  const std::uint64_t v = virt.now();
  const std::uint64_t p = phys.now();
  const std::uint64_t diff = p - v - virtual_offset; // ~0: a few instructions between the reads
  check(diff < platform::ticks_per_ms(), phase, "virtual count = physical count - CNTVOFF");
}

// The timers, per level.
using secure_t = platform::secure_timer;
auto &el3_secure = timer_at<secure_t, 3>;
auto &el3_el1_physical = timer_at<regs::el1_physical_timer, 3>;
auto &el3_el2_physical = timer_at<regs::el2_physical_timer, 3>;
auto &sel1_secure = timer_at<secure_t, 4>;
auto &sel1_el1_physical = timer_at<regs::el1_physical_timer, 4>;
auto &sel1_el1_virtual = timer_at<regs::el1_virtual_timer, 4>;
auto &sel1_el2_physical = timer_at<regs::el2_physical_timer, 4>;
auto &el2_el2_physical = timer_at<regs::el2_physical_timer, 2>;
#if defined(__aarch64__)
auto &el2_el2_virtual = timer_at<regs::el2_virtual_timer, 2>;
#endif
auto &el1_el1_physical = timer_at<regs::el1_physical_timer, 1>;
auto &el1_el1_virtual = timer_at<regs::el1_virtual_timer, 1>;
auto &el1_el2_physical = timer_at<regs::el2_physical_timer, 1>;

// ============================================================================
// The levels
// ============================================================================

constexpr std::initializer_list<std::uint32_t> non_secure_ppis = {26, 27, 28, 30};

void stage_el3() noexcept {
  const char *phase = platform::has_secure_el1 ? "EL3" : "EL3 (Secure SVC)";
  if (!gic_init(secure_gic, gic::world::secure, phase))
    return;
  level_dispatch = dispatch_secure;

  control_t control;
  const std::uint64_t hz = control.frequency();
  const bool set = static_cast<bool>(control.set_frequency(static_cast<std::uint32_t>(hz / 2)));
  const std::uint64_t halved = control.frequency();
  (void)control.set_frequency(static_cast<std::uint32_t>(hz));
  check(set && halved == hz / 2 && control.frequency() == hz, phase, "CNTFRQ set and restored");
  if constexpr (platform::has_secure_el1) {
    check(static_cast<bool>(control.set_secure_el1_access(false)), phase,
          "Secure EL1 not allowed the Secure physical timer (SCR_EL3.ST clear)");
  } else {
    check(control.set_secure_el1_access(true).error() == reloco::error::unsupported_operation, phase,
          "no SCR.ST in AArch32");
  }
  counter_checks(phase, true);

  platform::enable_interrupts();
  interrupt_checks<el3_secure>(secure_gic, phase, "Secure physical timer (PPI 29, Group 0)");
  if constexpr (platform::has_secure_el1) {
    polled_checks<el3_el1_physical>(phase, "EL1 physical timer");
    if (platform::has_el2())
      polled_checks<el3_el2_physical>(phase, "EL2 physical timer");
  } else {
    refused<el3_el2_physical>(phase, "EL2 physical timer (Hyp mode's)");
  }
  platform::disable_interrupts();
  check(stray == 0, phase, "no stray interrupt");
}

extern "C" void enter_secure_el1(void (*entry)(), void *stack_top);
extern "C" void secure_el1_entry();
extern "C" void enter_el2(void (*entry)(), void *stack_top);
extern "C" void enter_el1_from_el3(void (*entry)(), void *stack_top);
extern "C" void leave_secure(void (*entry)(), void *stack_top, unsigned mode);
extern "C" void el2_entry();
extern "C" void enter_el1(void (*entry)(), void *stack_top);
extern "C" void el1_entry();
extern "C" char __secure_el1_stack_top[];
extern "C" char __el2_stack_top[];
extern "C" char __el1_stack_top[];

/** EL3, its tests done: the Non-secure timers' PPIs to Non-secure Group 1, the Secure timer armed (it fires while
 * the Non-secure levels run, taken by EL3), down to EL2 or EL1. */
[[noreturn]] void leave_el3() noexcept {
  const char *phase = platform::has_secure_el1 ? "EL3" : "EL3 (Secure SVC)";
  for (const std::uint32_t ppi : non_secure_ppis) {
    (void)secure_gic.set_group(ppi, gic::group1_non_secure);
    (void)secure_gic.set_priority(ppi, secure_gic.default_priority(gic::group1_non_secure));
  }
  irqc_ref pic(secure_gic);
  auto src = pic.map_intr(irq_map_data::from_gsi(el3_secure.interrupt()));
  monitor_dispatch = dispatch_secure;
  hits<el3_secure> = 0;
  timer_ref t(el3_secure);
  const bool ok = src && pic.setup_intr(*src, el3_secure.interrupt_config(), on_ppi<el3_secure>) &&
                  t.start(duration::from_millis(30));
  check(ok, phase, "Secure physical timer armed for 30 ms before leaving the Secure world");
  if (platform::has_el2()) {
    rt::print("  -> Non-secure EL2\n");
#if defined(__aarch64__)
    enter_el2(el2_entry, __el2_stack_top);
#else
    leave_secure(el2_entry, __el2_stack_top, 0x1A);
#endif
  } else {
    rt::print("  -> Non-secure EL1\n");
#if defined(__aarch64__)
    enter_el1_from_el3(el1_entry, __el1_stack_top);
#else
    leave_secure(el1_entry, __el1_stack_top, 0x13);
#endif
  }
  for (;;) {
  }
}

} // namespace

extern "C" void timer_test_interrupt(int kind) {
  const dispatch_fn fn = kind == 2 ? monitor_dispatch : level_dispatch;
  if (fn != nullptr)
    fn();
  else
    stray = stray + 1;
}

/** A synchronous exception from the level below, at EL3 (SMC, trapped access) or EL2 (HVC, trapped access). */
extern "C" void timer_test_lower_sync(int) {
  const platform::trap t = platform::lower_trap();
  control_t control;
  if (t.ec == platform::ec_smc && t.imm == 1) { // Secure EL1 asks for the Secure physical timer.
    (void)control.set_secure_el1_access(true);
    return;
  }
  if (t.ec == platform::ec_smc && t.imm == 0) // Secure EL1 is done: EL3 carries on.
    leave_el3();
  if (t.ec == platform::ec_hvc && t.imm == 1) { // EL1 asks for its physical timer.
    (void)control.set_el1_access({true, true});
    return;
  }
  if (platform::is_trapped_access(t.ec)) {
    traps = traps + 1;
    platform::skip_trapped();
    return;
  }
  rt::print("\nunexpected trap from the level below, class ");
  rt::print_hex(t.ec);
  rt::print("\n");
  platform::exit(102);
}

extern "C" void secure_el1_main() {
  const char *phase = "Secure EL1";
  rt::print("  in Secure EL1\n");
  refused<sel1_el2_physical>(phase, "EL2 physical timer");
  traps = 0;
  (void)sel1_secure.try_init();
  check(traps >= 1, phase, "Secure physical timer", "trapped to EL3 while SCR_EL3.ST is clear");
  platform::smc_grant();
  traps = 0;
  polled_checks<sel1_secure>(phase, "Secure physical timer (SCR_EL3.ST set by EL3)");
  check(traps == 0, phase, "Secure physical timer", "no longer trapped");
  polled_checks<sel1_el1_physical>(phase, "EL1 physical timer");
  polled_checks<sel1_el1_virtual>(phase, "EL1 virtual timer");
  counter_checks(phase, true);
  rt::print("  -> EL3\n");
  platform::smc_done();
  finish(); // Not reached: EL3 carries on.
}

extern "C" void el2_main() {
  const char *phase = platform::has_secure_el1 ? "EL2" : "EL2 (Hyp)";
  rt::print("  in Non-secure EL2\n");
  platform::route_irqs_to_el2(true);
  if (!gic_init(non_secure_gic, gic::world::non_secure, phase))
    finish();
  level_dispatch = dispatch_non_secure;

  control_t control;
  const std::uint64_t offset = platform::physical_count() - 1000; // The virtual count restarts near 1000.
  const bool set = static_cast<bool>(control.set_virtual_offset(offset));
  const auto read = control.virtual_offset();
  check(set && read && *read == offset, phase, "CNTVOFF set");
  virtual_offset = offset;
  const bool withheld = static_cast<bool>(control.set_el1_access({true, false}));
  const auto access = control.el1_access();
  check(withheld && access && access->physical_counter && !access->physical_timer, phase,
        "EL1 may read the physical counter, not use the physical timer (CNTHCTL)");
  counter_checks(phase, true);

  platform::enable_interrupts();
  interrupt_checks<el2_el2_physical>(non_secure_gic, phase, "EL2 physical timer (PPI 26)");
#if defined(__aarch64__)
  if (platform::has_el2_virtual_timer())
    interrupt_checks<el2_el2_virtual>(non_secure_gic, phase, "EL2 virtual timer (PPI 28, with CNTVOFF set)");
  else
    rt::print("    no EL2 virtual timer (FEAT_VHE)\n");
#endif
  platform::disable_interrupts();
  check(stray == 0, phase, "no stray interrupt");
  platform::route_irqs_to_el2(false);
  came_through_el2 = true;
  rt::print("  -> Non-secure EL1\n");
  enter_el1(el1_entry, __el1_stack_top);
}

extern "C" void el1_main() {
  const char *phase = "EL1";
  rt::print("  in Non-secure EL1\n");
  if (!gic_init(non_secure_gic, gic::world::non_secure, phase))
    finish();
  level_dispatch = dispatch_non_secure;
  if (platform::has_el2())
    refused<el1_el2_physical>(phase, "EL2 physical timer");

  control_t control;
#if defined(__aarch64__)
  check(control.set_virtual_offset(0).error() == reloco::error::permission_denied, phase,
        "CNTVOFF is EL2's (permission_denied)");
#endif
  const bool set = static_cast<bool>(control.set_el0_access({true, true, false, true}));
  const auto access = control.el0_access();
  check(set && access && access->physical_counter && access->virtual_counter && !access->physical_timer &&
            access->virtual_timer,
        phase, "what EL0 may use (CNTKCTL)");
  counter_checks(phase, true);

  if (came_through_el2) {
    traps = 0;
    (void)el1_el1_physical.try_init();
    check(traps >= 1, phase, "EL1 physical timer", "trapped to EL2 while CNTHCTL withholds it");
    platform::hvc_grant();
    traps = 0;
  }
  platform::enable_interrupts();
  interrupt_checks<el1_el1_physical>(non_secure_gic, phase, "EL1 physical timer (PPI 30)");
  interrupt_checks<el1_el1_virtual>(non_secure_gic, phase, "EL1 virtual timer (PPI 27)");
  polled_checks<el1_el1_virtual>(phase, "EL1 virtual timer");
  if (came_through_el2)
    check(traps == 0, phase, "EL1 physical timer", "no longer trapped once EL2 allowed it");
  check(stray == 0, phase, "no stray interrupt");
  if (booted_secure)
    check(wait_for(hits<el3_secure>, 1, 200), phase, "Secure timer's FIQ taken by EL3 while the Non-secure levels ran");
  finish();
}

extern "C" void test_main() {
  const unsigned level = platform::boot_level();
  const char digit[2] = {static_cast<char>('0' + level), '\0'};
  rt::print("\nstructo generic timer test (" STRUCTO_TEST_ARCH ")\n  booted at EL");
  rt::print(digit);
  rt::print(platform::has_el2() ? ", EL2 present" : ", no EL2");
  rt::print(platform::has_el2_virtual_timer() ? ", EL2 virtual timer present\n" : "\n");
  booted_secure = level == 3;
  switch (level) {
  case 3:
    stage_el3();
    if (failures != 0)
      finish();
    if constexpr (platform::has_secure_el1) {
#if defined(__aarch64__)
      rt::print("  -> Secure EL1\n");
      enter_secure_el1(secure_el1_entry, __secure_el1_stack_top);
#endif
    }
    leave_el3();
  case 2:
    el2_main();
    break;
  default:
    el1_main();
    break;
  }
  finish();
}
