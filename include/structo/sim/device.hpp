// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file device.hpp
 * @brief `structo::sim::device`: a non-owning handle (context pointer + table of raw function pointers) over one
 * simulated hardware block with an MMIO window. Anything that can serve `access()` can be mapped on a `bus`:
 * a `reg_bank`-based block, a hand-written model, or another `bus` (hierarchy).
 *
 * @code
 * // A minimal hand-written block: a 32-bit scratch register at offset 0.
 * struct scratch { std::uint32_t value = 0; };
 *
 * // ctx: the block; offset: byte offset inside the window; t: the transaction (t->data is the result of a read,
 * // the value of a write).
 * static structo::sim::bus_status scratch_access(void *ctx, std::uint64_t offset, structo::sim::txn *t) noexcept {
 *   auto *s = static_cast<scratch *>(ctx);
 *   if (offset != 0 || t->size != 4) return structo::sim::bus_status::bad_access;
 *   if (t->write) s->value = static_cast<std::uint32_t>(t->data); else t->data = s->value;
 *   return structo::sim::bus_status::ok;
 * }
 * static void scratch_reset(void *ctx) noexcept { static_cast<scratch *>(ctx)->value = 0; }
 *
 * static constexpr structo::sim::device_ops scratch_ops{&scratch_access, &scratch_reset}; // reset may be nullptr
 * scratch blk;
 * structo::sim::device dev(&scratch_ops, &blk, 0x1000, "scratch");  // window size 0x1000 bytes
 * @endcode
 */

#include "sim_types.hpp"

#include <reloco/lifetime.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief Function-pointer table implemented by a simulated block. */
struct device_ops {
  /** Serve one access at byte @p offset inside the window; fill `t->data` for reads. Must not be null. */
  bus_status (*access)(void *ctx, std::uint64_t offset, txn *t) noexcept = nullptr;
  /** Return the block to its power-on state. May be null (nothing to reset). */
  void (*reset)(void *ctx) noexcept = nullptr;
};

/** @brief Non-owning handle over a simulated block: ops table, block context, window size and a debug name. */
class RELOCO_POINTER device {
public:
  constexpr device() noexcept = default;

  /** @param ops Table of function pointers; must outlive the handle. @param ctx Passed back to every call.
   * @param size Window size in bytes. @param name Static string for diagnostics (may be null). */
  constexpr device(const device_ops *ops RELOCO_LIFETIMEBOUND, void *ctx RELOCO_LIFETIMEBOUND, std::uint64_t size,
                   const char *RELOCO_STATIC_STR name = nullptr) noexcept
      : ops_(ops), ctx_(ctx), size_(size), name_(name) {}

  [[nodiscard]] constexpr explicit operator bool() const noexcept { return ops_ != nullptr && ops_->access != nullptr; }
  [[nodiscard]] constexpr std::uint64_t size() const noexcept { return size_; }
  [[nodiscard]] constexpr const char *name() const noexcept { return name_ != nullptr ? name_ : "?"; }

  /** @brief Forwards an access; `decode_error` when unbound. */
  [[nodiscard]] bus_status access(std::uint64_t offset, txn *t) const noexcept {
    return *this ? ops_->access(ctx_, offset, t) : bus_status::decode_error;
  }

  /** @brief Resets the block if it supports it. */
  void reset() const noexcept {
    if (ops_ != nullptr && ops_->reset != nullptr)
      ops_->reset(ctx_);
  }

private:
  const device_ops *ops_ = nullptr;
  void *ctx_ = nullptr;
  std::uint64_t size_ = 0;
  const char *name_ = nullptr;
};

} // namespace structo::sim
