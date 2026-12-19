// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file reactor.hpp
 * @brief The event loop the boot loader's components run on: `reloco::io::reactor`, the build's default reactor.
 * C++20 only (the components are coroutines).
 *
 * The components (network stack, USB stack, shell, debug menu, editor) run as `reloco::local_task` coroutines on a
 * single-threaded reactor: they wait with `reloco::io::sleep_for`, `reloco::io::wait_event`, `reloco::io::schedule`
 * (let the others run), are started with `reloco::io::spawn` or a `task_handle` (join, abort), and serve hardware
 * that cannot interrupt with a `reactor::poller`. Which platform the reactor runs on is the build's choice, through
 * `RELOCO_IO_PLATFORM` (and `RELOCO_IO_PLATFORM_HEADER`):
 *
 * - on a board, `structo::io::bare_metal_platform<board_os>` (interrupts wake the loop, which sleeps in WFI);
 * - in a Linux demo, the default (epoll);
 * - in tests, `reloco::io::manual_platform`, whose simulated clock jumps to the next timer.
 *
 * @code
 * reloco::local_task<void> blink(const structo::bootldr::reactor &r) {
 *   for (;;) {
 *     toggle_led();
 *     co_await co_await reloco::io::sleep_for(r, reloco::duration::from_millis(500));
 *   }
 * }
 *
 * structo::bootldr::reactor r;
 * (void)r.open();
 * (void)reloco::io::spawn(r, blink(r));
 * (void)r.run();
 * @endcode
 */

#include <reloco/coroutine.hpp>

#if RELOCO_HAS_COROUTINES

#include <reloco/instant.hpp>
#include <reloco/io/coroutine.hpp>
#include <reloco/io/platform.hpp>

#include <cstdint>

#if !RELOCO_IO_HAS_DEFAULT_PLATFORM
#error "structo::bootldr needs a default reloco::io platform: define RELOCO_IO_PLATFORM (and RELOCO_IO_PLATFORM_HEADER)"
#endif

namespace structo::bootldr {

/** @brief The reactor the boot loader's components run on. */
using reactor = reloco::io::reactor;

/** @brief A task the caller keeps: `spawn`, `co_await join()`, `abort()` (see `reloco::io::task_handle`). */
template <typename T = void> using task_handle = reloco::io::task_handle<reactor, T>;

/** @brief The reactor's clock in milliseconds, for protocols that count time that way (DHCP, TFTP). */
[[nodiscard]] inline std::uint64_t now_ms(const reactor &r) noexcept {
  return (r.now() - reloco::instant()).as_millis();
}

} // namespace structo::bootldr

#endif // RELOCO_HAS_COROUTINES
