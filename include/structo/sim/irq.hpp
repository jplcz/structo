// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file irq.hpp
 * @brief `structo::sim::irq_out`: an interrupt/event output line of a simulated block. The block drives it;
 * whoever wires it up (an interrupt-controller model, the pseudo-driver's host glue, a test) installs a raw
 * function-pointer sink that is called on every level *change*.
 *
 * @code
 * // sink: called with the new level whenever the line changes; ctx: whatever was passed to connect().
 * static void on_irq(void *ctx, bool level) noexcept { *static_cast<bool *>(ctx) = level; }
 *
 * bool gic_pin = false;
 * structo::sim::irq_out line;
 * line.connect(&on_irq, &gic_pin);
 * line.set(true);   // sink(true)
 * line.set(true);   // no change, no call
 * line.pulse();     // line is high: goes low (sink(false)), then high and low again
 * @endcode
 */

#include <reloco/lifetime.hpp>

namespace structo::sim {

/** @brief Level-change callback. */
using irq_sink_fn = void (*)(void *ctx, bool level) noexcept;

/** @brief One interrupt output line. Edge-triggered consumers see every change; level consumers read `level()`. */
class RELOCO_POINTER irq_out {
public:
  /** @brief Installs the sink (replacing any previous). If the line is high, the sink is told immediately. */
  void connect(irq_sink_fn sink, void *ctx RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    sink_ = sink;
    ctx_ = ctx;
    if (sink_ != nullptr && level_)
      sink_(ctx_, true);
  }

  /** @brief Detaches the sink. */
  void disconnect() noexcept {
    sink_ = nullptr;
    ctx_ = nullptr;
  }

  /** @brief Drives the line; the sink is called only if the level changed. */
  void set(bool level) noexcept {
    if (level == level_)
      return;
    level_ = level;
    ++changes_;
    if (sink_ != nullptr)
      sink_(ctx_, level_);
  }

  /** @brief Produces a rising then falling edge (the line is forced low first if it was high). Ends low. */
  void pulse() noexcept {
    set(false);
    set(true);
    set(false);
  }

  [[nodiscard]] bool level() const noexcept { return level_; }

  /** @brief Number of level changes since construction (handy in tests). */
  [[nodiscard]] unsigned changes() const noexcept { return changes_; }

private:
  irq_sink_fn sink_ = nullptr;
  void *ctx_ = nullptr;
  bool level_ = false;
  unsigned changes_ = 0;
};

} // namespace structo::sim
