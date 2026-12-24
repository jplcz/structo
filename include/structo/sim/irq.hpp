// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file irq.hpp
 * @brief `structo::sim::irq_out`: an interrupt/event output line of a simulated block. The block drives it;
 * whoever wires it up (an interrupt-controller model, the pseudo-driver's host glue, a test) installs a sink
 * (a borrowed callable) that is called on every level *change*.
 *
 * @code
 * // sink: called with the new level whenever the line changes.
 * bool gic_pin = false;
 * auto on_irq = [&gic_pin](bool level) noexcept { gic_pin = level; };
 *
 * structo::sim::irq_out line;
 * line.connect(on_irq);
 * line.set(true);   // sink(true)
 * line.set(true);   // no change, no call
 * line.pulse();     // line is high: goes low (sink(false)), then high and low again
 * @endcode
 */

#include <reloco/cell.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

namespace structo::sim {

/** @brief Level-change callback. */
using irq_sink_fn = reloco::function_ref<void(bool level)>;

/** @brief One interrupt output line. Edge-triggered consumers see every change; level consumers read `level()`. */
class RELOCO_POINTER irq_out {
public:
  /** @brief Installs the sink (replacing any previous). If the line is high, the sink is told immediately. */
  void connect(irq_sink_fn sink RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    sink_ = sink;
    if (level_.get())
      sink(true);
  }

  /** @brief Detaches the sink. */
  void disconnect() noexcept { sink_.reset(); }

  /** @brief Drives the line; the sink is called only if the level changed. Shared (`&self`): the block that owns
   * the line drives it from its const operations. */
  void set(bool level) const noexcept {
    if (level == level_.get())
      return;
    level_.set(level);
    changes_.set(changes_.get() + 1);
    if (sink_)
      (*sink_)(level);
  }

  /** @brief Produces a rising then falling edge (the line is forced low first if it was high). Ends low. */
  void pulse() const noexcept {
    set(false);
    set(true);
    set(false);
  }

  [[nodiscard]] bool level() const noexcept { return level_.get(); }

  /** @brief Number of level changes since construction (handy in tests). */
  [[nodiscard]] unsigned changes() const noexcept { return changes_.get(); }

private:
  reloco::optional<irq_sink_fn> sink_{};
  reloco::cell<bool> level_{false};
  reloco::cell<unsigned> changes_{0};
};

} // namespace structo::sim
