// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file reg_bank.hpp
 * @brief `structo::sim::reg_bank<N>`: a declarative bank of `N` 32-bit registers -- reset values, read-only bits,
 * write-1-to-clear / write-1-to-set bits, locked-after-write bits and side-effect hooks (the owning block's
 * `on_read`/`on_write`) -- served through `device`. This is the building block for most simulated peripherals.
 *
 * The bank is shared (Rust `&self`): its registers are cells, so a block's hooks may read and set any register of
 * the bank while it serves an access, and the bank, its block and the bus all reach it through const references.
 *
 * Software write semantics for a register with the masks below (`old` = stored value, `raw` = written value):
 * @code
 *   plain   = ~(ro_mask | w1c_mask | w1s_mask)
 *   new     = (old & ~plain) | (raw & plain)       // RW bits take the written value, the rest keep their value
 *   new    &= ~(raw & w1c_mask)                    // write-1-to-clear
 *   new    |=  (raw & w1s_mask)                    // write-1-to-set
 *   if (locked()) new = (old & lock_mask) | (new & ~lock_mask)   // lock_mask bits freeze after lock()
 *   new     = model.on_write(index, old, new, raw) // hook_write registers: the block has the last word
 * @endcode
 * Access sizes 1/2/4 hit a lane of one register (sub-word writes merge into the current value); size 8 is split
 * into two 32-bit accesses, low word first. Accesses must be naturally aligned (8-byte ones may be 4-aligned).
 *
 * @code
 * // A UART-like block: STATUS (RO, RX/TX bits), CTRL (RW), IRQ_STATUS (W1C), DOORBELL (write triggers action).
 * enum : std::size_t { STATUS, CTRL, IRQ_STATUS, DOORBELL, NREGS };
 *
 * // offset, reset_value, ro_mask, w1c_mask, w1s_mask, lock_mask, hook_read, hook_write
 * static constexpr reloco::array<structo::sim::reg_def, NREGS> defs{{
 *   {0x00, 0x0000'0001, 0xffff'ffff, 0, 0, 0, false, false},   // STATUS: all bits read-only
 *   {0x04, 0x0000'0000, 0, 0, 0, 0, false, false},             // CTRL: plain RW
 *   {0x08, 0x0000'0000, 0, 0xffff'ffff, 0, 0, false, false},   // IRQ_STATUS: write 1 to clear
 *   {0x0c, 0x0000'0000, 0, 0, 0, 0, false, true},              // DOORBELL
 * }};
 *
 * struct blk {
 *   structo::sim::reg_bank<NREGS> regs{defs};
 *   structo::sim::irq_out irq;
 *   reloco::cell<unsigned> doorbells{0};
 *
 *   // The device interface: the bank serves the access and calls back into this block's hooks.
 *   structo::sim::bus_status access(std::uint64_t offset, structo::sim::txn &t) const noexcept {
 *     return regs.access(offset, t, *this);
 *   }
 *   std::uint32_t on_read(std::size_t, std::uint32_t value) const noexcept { return value; }
 *   // index: register index in the table; old_value: stored value before the write; new_value: value after mask
 *   // processing; raw: exactly what software wrote. Returns the value to store.
 *   std::uint32_t on_write(std::size_t index, std::uint32_t, std::uint32_t new_value, std::uint32_t) const noexcept {
 *     if (index == DOORBELL) { doorbells.set(doorbells.get() + 1); return 0; }   // action, nothing stored
 *     if (index == IRQ_STATUS && new_value == 0) irq.set(false);                  // all pending cleared
 *     return new_value;
 *   }
 * };
 * blk b;
 * structo::sim::device dev(b, 0x1000, "uart");  // 4 KiB window
 * @endcode
 */

#include "device.hpp"
#include "sim_types.hpp"

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/value_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief Static description of one 32-bit register. Aggregate; define tables as `static constexpr`. */
struct reg_def {
  std::uint32_t offset = 0;      ///< Byte offset in the window; 4-byte aligned.
  std::uint32_t reset_value = 0; ///< Value after reset.
  std::uint32_t ro_mask = 0;     ///< Bits software cannot change.
  std::uint32_t w1c_mask = 0;    ///< Bits cleared by writing 1.
  std::uint32_t w1s_mask = 0;    ///< Bits set by writing 1.
  std::uint32_t lock_mask = 0;   ///< Bits frozen once the bank is locked (see `reg_bank::lock()`); 0 = never frozen.
  bool hook_read = false;        ///< Reads go through the block's `on_read`.
  bool hook_write = false;       ///< Writes go through the block's `on_write`.
};

namespace detail {
/** The hooks of a bank served without a block: reads and writes keep their value. */
struct no_reg_hooks {
  [[nodiscard]] static constexpr std::uint32_t on_read(std::size_t, std::uint32_t value) noexcept { return value; }
  [[nodiscard]] static constexpr std::uint32_t on_write(std::size_t, std::uint32_t, std::uint32_t new_value,
                                                        std::uint32_t) noexcept {
    return new_value;
  }
};
} // namespace detail

/** @brief Bank of `N` registers described by a caller-owned `reg_def` table. Not internally synchronized. */
template <std::size_t N> class RELOCO_POINTER reg_bank {
  static_assert(N >= 1, "reg_bank needs at least one register");

public:
  /** @param defs Register table; must outlive the bank. Offsets must be unique and 4-aligned (checked by
   * `valid()`). */
  constexpr explicit reg_bank(const reloco::array<reg_def, N> &defs RELOCO_LIFETIMEBOUND) noexcept : defs_(defs) {
    reset();
  }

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

  /** @brief Restores reset values and drops the lock. A block resets its own state after this. */
  constexpr void reset() const noexcept {
    for (std::size_t i = 0; i < N; ++i)
      values_[i].set((*defs_)[i].reset_value);
    locked_.set(false);
  }

  /** @brief Freezes every bit in each register's `lock_mask` until `reset()` (sticky, like a hardware lock bit). */
  constexpr void lock() const noexcept { locked_.set(true); }
  [[nodiscard]] constexpr bool locked() const noexcept { return locked_.get(); }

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
    return values_[index].get();
  }

  /** @brief Current value or `out_of_range`. */
  [[nodiscard]] reloco::result<std::uint32_t> try_value(std::size_t index) const noexcept {
    if (index >= N)
      return reloco::unexpected(reloco::error::out_of_range);
    return values_[index].get();
  }

  /** @brief Stores @p v unconditionally; traps if @p index is out of range. */
  void set_value(std::size_t index, std::uint32_t v) const noexcept {
    RELOCO_ASSERT(index < N, "register index out of range");
    values_[index].set(v);
  }

  /** @brief Sets the bits of @p mask (e.g. raising an interrupt status bit). */
  void set_bits(std::size_t index, std::uint32_t mask) const noexcept { set_value(index, value(index) | mask); }

  /** @brief Clears the bits of @p mask. */
  void clear_bits(std::size_t index, std::uint32_t mask) const noexcept { set_value(index, value(index) & ~mask); }

  // ---- Software-side access (what the bus does). ----

  /** @brief Serves one bus access at window offset @p offset, with no hooks; see the file comment for the rules. */
  [[nodiscard]] bus_status access(std::uint64_t offset, txn &t) const noexcept {
    return access(offset, t, detail::no_reg_hooks{});
  }

  /**
   * @brief Serves one bus access at window offset @p offset; registers marked `hook_read`/`hook_write` go through
   * @p model's `on_read(index, value)` / `on_write(index, old_value, new_value, raw)` (both `const`: the model is
   * shared, like the bank). See the file comment for the rules.
   */
  template <typename Model>
  [[nodiscard]] bus_status access(std::uint64_t offset, txn &t, const Model &model) const noexcept {
    const unsigned size = t.size;
    if (!valid_access_size(size) || offset > UINT32_MAX)
      return bus_status::bad_access;
    if (size == 8) {
      if ((offset & 3u) != 0)
        return bus_status::bad_access;
      std::uint64_t lo = 0;
      std::uint64_t hi = 0;
      auto st =
          word_access(static_cast<std::uint32_t>(offset & 0xffff'ffffu), 4, t.write, t.data & 0xffff'ffffu, lo, model);
      if (st != bus_status::ok)
        return st;
      st = word_access(static_cast<std::uint32_t>(offset & 0xffff'ffffu) + 4, 4, t.write, t.data >> 32, hi, model);
      if (st != bus_status::ok)
        return st;
      if (!t.write)
        t.data = lo | (hi << 32);
      return bus_status::ok;
    }
    if ((offset % size) != 0)
      return bus_status::bad_access;
    std::uint64_t out = 0;
    const auto st = word_access(static_cast<std::uint32_t>(offset & 0xffff'ffffu), size, t.write, t.data, out, model);
    if (st == bus_status::ok && !t.write)
      t.data = out;
    return st;
  }

private:
  template <typename Model>
  bus_status word_access(std::uint32_t offset, unsigned size, bool write, std::uint64_t data, std::uint64_t &out,
                         const Model &model) const noexcept {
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
      out = 0;
      return bus_status::ok;
    }
    const reg_def &d = (*defs_)[idx];
    const auto lane = static_cast<std::uint32_t>(size_mask(size) & 0xffff'ffffu);
    if (!write) {
      std::uint32_t v = values_[idx].get();
      if (d.hook_read)
        v = model.on_read(idx, v);
      out = (v >> shift) & lane;
      return bus_status::ok;
    }
    const std::uint32_t old = values_[idx].get();
    // Sub-word writes only drive their lane; other lanes are written as "no-op" (0 for W1x bits, unchanged for RW).
    const std::uint32_t lane_mask = lane << shift;
    const std::uint32_t raw = static_cast<std::uint32_t>((data << shift) & 0xffff'ffffu) & lane_mask;
    const std::uint32_t plain = ~(d.ro_mask | d.w1c_mask | d.w1s_mask) & lane_mask;
    std::uint32_t next = (old & ~plain) | (raw & plain);
    next &= ~(raw & d.w1c_mask);
    next |= (raw & d.w1s_mask);
    if (locked_.get())
      next = (old & d.lock_mask) | (next & ~d.lock_mask);
    if (d.hook_write)
      next = model.on_write(idx, old, next, raw);
    values_[idx].set(next);
    return bus_status::ok;
  }

  reloco::value_ref<const reloco::array<reg_def, N>> defs_;
  reloco::array<reloco::cell<std::uint32_t>, N> values_{};
  bool strict_ = false;
  reloco::cell<bool> locked_{false};
};

/** @brief Wraps @p bank as a mappable `device` with a @p window_size byte window. The bank must outlive it. */
template <std::size_t N>
[[nodiscard]] device make_device(const reg_bank<N> &bank RELOCO_LIFETIMEBOUND, std::uint64_t window_size,
                                 const char *RELOCO_STATIC_STR name = nullptr) noexcept {
  return device(bank, window_size, name);
}

} // namespace structo::sim
