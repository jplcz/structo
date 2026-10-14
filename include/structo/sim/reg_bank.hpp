// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file reg_bank.hpp
 * @brief `structo::sim::reg_bank<N>`: a declarative bank of `N` 32-bit registers -- reset values, read-only bits,
 * write-1-to-clear / write-1-to-set bits, locked-after-write bits and side-effect hooks (raw function pointers) --
 * served through `device`. This is the building block for most simulated peripherals.
 *
 * Software write semantics for a register with the masks below (`old` = stored value, `raw` = written value):
 * @code
 *   plain   = ~(ro_mask | w1c_mask | w1s_mask)
 *   new     = (old & ~plain) | (raw & plain)       // RW bits take the written value, the rest keep their value
 *   new    &= ~(raw & w1c_mask)                    // write-1-to-clear
 *   new    |=  (raw & w1s_mask)                    // write-1-to-set
 *   if (locked()) new = (old & lock_mask) | (new & ~lock_mask)   // lock_mask bits freeze after lock()
 *   new     = on_write(ctx, index, old, new, raw)  // optional hook has the last word; its result is stored
 * @endcode
 * Access sizes 1/2/4 hit a lane of one register (sub-word writes merge into the current value); size 8 is split
 * into two 32-bit accesses, low word first. Accesses must be naturally aligned (8-byte ones may be 4-aligned).
 *
 * @code
 * // A UART-like block: STATUS (RO, RX/TX bits), CTRL (RW), IRQ_STATUS (W1C), DOORBELL (write triggers action).
 * enum : std::size_t { STATUS, CTRL, IRQ_STATUS, DOORBELL, NREGS };
 *
 * struct blk { structo::sim::irq_out irq; unsigned doorbells = 0; };
 *
 * // ctx: the block; index: register index in the table; old_value: stored value before the write;
 * // new_value: value after mask processing; raw: exactly what software wrote. Returns the value to store.
 * static std::uint32_t on_write(void *ctx, std::size_t index, std::uint32_t old_value, std::uint32_t new_value,
 *                               std::uint32_t raw) noexcept {
 *   auto *b = static_cast<blk *>(ctx);
 *   if (index == DOORBELL) { ++b->doorbells; return 0; }           // action, nothing stored
 *   if (index == IRQ_STATUS && new_value == 0) b->irq.set(false);  // all pending cleared: drop the line
 *   return new_value;
 * }
 *
 * // offset, reset_value, ro_mask, w1c_mask, w1s_mask, lock_mask, on_read, on_write (nullptr = none)
 * static constexpr reloco::array<structo::sim::reg_def, NREGS> defs{{
 *   {0x00, 0x0000'0001, 0xffff'ffff, 0, 0, 0, nullptr, nullptr},   // STATUS: all bits read-only
 *   {0x04, 0x0000'0000, 0, 0, 0, 0, nullptr, nullptr},             // CTRL: plain RW
 *   {0x08, 0x0000'0000, 0, 0xffff'ffff, 0, 0, nullptr, nullptr},   // IRQ_STATUS: write 1 to clear
 *   {0x0c, 0x0000'0000, 0, 0, 0, 0, nullptr, &on_write},           // DOORBELL
 * }};
 * blk b;
 * structo::sim::reg_bank<NREGS> regs(defs);   // defs must outlive the bank
 * regs.set_context(&b);                       // passed to every hook
 * structo::sim::device dev = structo::sim::make_device(regs, 0x1000, "uart");  // 4 KiB window
 * @endcode
 */

#include "device.hpp"
#include "sim_types.hpp"

#include <reloco/array.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/value_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief Read hook: may replace the value software sees (and perform read side effects, e.g. clear-on-read). */
using reg_read_fn = std::uint32_t (*)(void *ctx, std::size_t index, std::uint32_t value) noexcept;

/** @brief Write hook: returns the value to store; see the file comment for the argument meaning. */
using reg_write_fn = std::uint32_t (*)(void *ctx, std::size_t index, std::uint32_t old_value, std::uint32_t new_value,
                                       std::uint32_t raw) noexcept;

/** @brief Static description of one 32-bit register. Aggregate; define tables as `static constexpr`. */
struct RELOCO_COPYABLE reg_def {
  std::uint32_t offset = 0;      ///< Byte offset in the window; 4-byte aligned.
  std::uint32_t reset_value = 0; ///< Value after reset.
  std::uint32_t ro_mask = 0;     ///< Bits software cannot change.
  std::uint32_t w1c_mask = 0;    ///< Bits cleared by writing 1.
  std::uint32_t w1s_mask = 0;    ///< Bits set by writing 1.
  std::uint32_t lock_mask = 0;   ///< Bits frozen once the bank is locked (see `reg_bank::lock()`); 0 = never frozen.
  reg_read_fn on_read = nullptr;
  reg_write_fn on_write = nullptr;
};

/** @brief Bank of `N` registers described by a caller-owned `reg_def` table. Not internally synchronized. */
template <std::size_t N> class RELOCO_POINTER reg_bank {
  static_assert(N >= 1, "reg_bank needs at least one register");

public:
  /** @param defs Register table; must outlive the bank. Offsets must be unique and 4-aligned (checked by
   * `valid()`). */
  constexpr explicit reg_bank(const reloco::array<reg_def, N> &defs RELOCO_LIFETIMEBOUND) noexcept : defs_(defs) {
    reset();
  }

  /** @brief Context passed to every read/write/reset hook. */
  constexpr void set_context(void *ctx) noexcept { ctx_ = ctx; }

  /** @brief Hook run at the end of `reset()` (e.g. to drop interrupt lines). */
  constexpr void set_reset_hook(void (*hook)(void *ctx) noexcept) noexcept { reset_hook_ = hook; }

  /** @brief Unmapped offsets: `false` (default) = read-as-zero/write-ignored, `true` = `bad_access`. */
  constexpr void set_strict(bool strict) noexcept { strict_ = strict; }

  /** @brief Whether the table is well formed: offsets 4-aligned and pairwise distinct. */
  [[nodiscard]] constexpr bool valid() const noexcept {
    for (std::size_t i = 0; i < N; ++i) {
      if (((*defs_)[i].offset & 3u) != 0)
        return false;
      for (std::size_t j = i + 1; j < N; ++j)
        if ((*defs_)[i].offset == (*defs_)[j].offset)
          return false;
    }
    return true;
  }

  [[nodiscard]] static constexpr std::size_t count() noexcept { return N; }

  /** @brief Restores reset values, drops the lock and runs the reset hook. */
  void reset() noexcept {
    for (std::size_t i = 0; i < N; ++i)
      values_[i] = (*defs_)[i].reset_value;
    locked_ = false;
    if (reset_hook_ != nullptr)
      reset_hook_(ctx_);
  }

  /** @brief Freezes every bit in each register's `lock_mask` until `reset()` (sticky, like a hardware lock bit). */
  constexpr void lock() noexcept { locked_ = true; }
  [[nodiscard]] constexpr bool locked() const noexcept { return locked_; }

  /** @brief Index of the register at byte @p offset (word-aligned), or `not_found`. */
  [[nodiscard]] reloco::result<std::size_t> try_find(std::uint32_t offset) const noexcept {
    for (std::size_t i = 0; i < N; ++i)
      if ((*defs_)[i].offset == offset)
        return i;
    return reloco::unexpected(reloco::error::not_found);
  }

  // ---- Hardware-side access: bypasses masks, locks and hooks (the block's own logic updates registers). ----

  /** @brief Current value; traps if @p index is out of range. */
  [[nodiscard]] std::uint32_t value(std::size_t index) const noexcept {
    RELOCO_ASSERT(index < N, "register index out of range");
    return values_[index];
  }

  /** @brief Current value or `out_of_range`. */
  [[nodiscard]] reloco::result<std::uint32_t> try_value(std::size_t index) const noexcept {
    if (index >= N)
      return reloco::unexpected(reloco::error::out_of_range);
    return values_[index];
  }

  /** @brief Stores @p v unconditionally; traps if @p index is out of range. */
  void set_value(std::size_t index, std::uint32_t v) noexcept {
    RELOCO_ASSERT(index < N, "register index out of range");
    values_[index] = v;
  }

  /** @brief Sets the bits of @p mask (e.g. raising an interrupt status bit). */
  void set_bits(std::size_t index, std::uint32_t mask) noexcept { set_value(index, value(index) | mask); }

  /** @brief Clears the bits of @p mask. */
  void clear_bits(std::size_t index, std::uint32_t mask) noexcept { set_value(index, value(index) & ~mask); }

  // ---- Software-side access (what the bus does). ----

  /** @brief Serves one bus access at window offset @p offset; see the file comment for the rules. */
  [[nodiscard]] bus_status access(std::uint64_t offset, txn *t) noexcept {
    const unsigned size = t->size;
    if (!valid_access_size(size) || offset > UINT32_MAX)
      return bus_status::bad_access;
    if (size == 8) {
      if ((offset & 3u) != 0)
        return bus_status::bad_access;
      std::uint64_t lo = 0;
      std::uint64_t hi = 0;
      auto st = word_access(static_cast<std::uint32_t>(offset & 0xffff'ffffu), 4, t->write, t->data & 0xffff'ffffu, &lo);
      if (st != bus_status::ok)
        return st;
      st = word_access(static_cast<std::uint32_t>(offset & 0xffff'ffffu) + 4, 4, t->write, t->data >> 32, &hi);
      if (st != bus_status::ok)
        return st;
      if (!t->write)
        t->data = lo | (hi << 32);
      return bus_status::ok;
    }
    if ((offset % size) != 0)
      return bus_status::bad_access;
    std::uint64_t out = 0;
    const auto st = word_access(static_cast<std::uint32_t>(offset & 0xffff'ffffu), size, t->write, t->data, &out);
    if (st == bus_status::ok && !t->write)
      t->data = out;
    return st;
  }

private:
  bus_status word_access(std::uint32_t offset, unsigned size, bool write, std::uint64_t data,
                         std::uint64_t *out) noexcept {
    const std::uint32_t word_off = offset & ~3u;
    const unsigned shift = (offset & 3u) * 8u;
    std::size_t idx = N;
    for (std::size_t i = 0; i < N; ++i) {
      if ((*defs_)[i].offset == word_off) {
        idx = i;
        break;
      }
    }
    if (idx == N) {
      if (strict_)
        return bus_status::bad_access;
      *out = 0;
      return bus_status::ok;
    }
    const reg_def &d = (*defs_)[idx];
    const auto lane = static_cast<std::uint32_t>(size_mask(size) & 0xffff'ffffu);
    if (!write) {
      std::uint32_t v = values_[idx];
      if (d.on_read != nullptr)
        v = d.on_read(ctx_, idx, v);
      *out = (v >> shift) & lane;
      return bus_status::ok;
    }
    const std::uint32_t old = values_[idx];
    // Sub-word writes only drive their lane; other lanes are written as "no-op" (0 for W1x bits, unchanged for RW).
    const std::uint32_t lane_mask = lane << shift;
    const std::uint32_t raw = static_cast<std::uint32_t>((data << shift) & 0xffff'ffffu) & lane_mask;
    const std::uint32_t plain = ~(d.ro_mask | d.w1c_mask | d.w1s_mask) & lane_mask;
    std::uint32_t next = (old & ~plain) | (raw & plain);
    next &= ~(raw & d.w1c_mask);
    next |= (raw & d.w1s_mask);
    if (locked_)
      next = (old & d.lock_mask) | (next & ~d.lock_mask);
    if (d.on_write != nullptr)
      next = d.on_write(ctx_, idx, old, next, raw);
    values_[idx] = next;
    return bus_status::ok;
  }

  reloco::value_ref<const reloco::array<reg_def, N>> defs_;
  reloco::array<std::uint32_t, N> values_{};
  void *ctx_ = nullptr;
  void (*reset_hook_)(void *ctx) noexcept = nullptr;
  bool strict_ = false;
  bool locked_ = false;
};

namespace detail {
template <std::size_t N> struct reg_bank_device_ops {
  // NOLINTNEXTLINE(reloco-no-raw-pointer): signature fixed by the device_ops function-pointer table
  static bus_status access(void *ctx, std::uint64_t offset, txn *t) noexcept {
    return static_cast<reg_bank<N> *>(ctx)->access(offset, t);
  }
  // NOLINTNEXTLINE(reloco-no-raw-pointer): signature fixed by the device_ops function-pointer table
  static void reset(void *ctx) noexcept { static_cast<reg_bank<N> *>(ctx)->reset(); }
  static constexpr device_ops ops{&access, &reset};
};
} // namespace detail

/** @brief Wraps @p bank as a mappable `device` with a @p window_size byte window. The bank must outlive it. */
template <std::size_t N>
[[nodiscard]] device make_device(reg_bank<N> &bank RELOCO_LIFETIMEBOUND, std::uint64_t window_size,
                                 const char *RELOCO_STATIC_STR name = nullptr) noexcept {
  return device(&detail::reg_bank_device_ops<N>::ops, &bank, window_size, name);
}

} // namespace structo::sim
