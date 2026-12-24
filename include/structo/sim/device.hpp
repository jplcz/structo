// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file device.hpp
 * @brief `structo::sim::device`: a non-owning handle over one simulated hardware block with an MMIO window, as
 * Rust's `&dyn Device`. Anything that can serve `access()` can be mapped on a `bus`: a `reg_bank`-based block, a
 * hand-written model, or another `bus` (hierarchy).
 *
 * Blocks are shared (Rust `&self`): the bus, filters, guards and the host all reach a block through const
 * references, so a block keeps its changing state in cells (`reloco::cell`, `reg_bank`'s registers).
 *
 * @code
 * // A minimal hand-written block: a 32-bit scratch register at offset 0.
 * struct scratch {
 *   reloco::cell<std::uint32_t> value{0};
 *
 *   // offset: byte offset inside the window; t: the transaction (t.data is the result of a read, the value of a
 *   // write).
 *   structo::sim::bus_status access(std::uint64_t offset, structo::sim::txn &t) const noexcept {
 *     if (offset != 0 || t.size != 4) return structo::sim::bus_status::bad_access;
 *     if (t.write) value.set(static_cast<std::uint32_t>(t.data)); else t.data = value.get();
 *     return structo::sim::bus_status::ok;
 *   }
 *   void reset() const noexcept { value.set(0); } // optional
 * };
 *
 * scratch blk;
 * structo::sim::device dev(blk, 0x1000, "scratch");  // window size 0x1000 bytes
 * @endcode
 */

#include "sim_types.hpp"

#include <structo/detail/erased_context.hpp>

#include <reloco/lifetime.hpp>
#include <reloco/static_ref.hpp>
#include <reloco/value_ptr.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace structo::sim {

namespace detail {
template <typename Block, typename = void> struct has_reset : std::false_type {};
template <typename Block>
struct has_reset<Block, std::void_t<decltype(std::declval<const Block &>().reset())>> : std::true_type {};
} // namespace detail

/** @brief Non-owning handle over a simulated block: the block, its window size and a debug name. */
class RELOCO_POINTER device {
public:
  constexpr device() noexcept = default;

  /** @param block Serves `access(offset, txn &) const`, and `reset() const` if it has one; must outlive the
   * handle. @param size Window size in bytes. @param name Static string for diagnostics (may be null). */
  template <typename Block, std::enable_if_t<!std::is_same_v<std::remove_cv_t<Block>, device>, int> = 0>
  device(const Block &block RELOCO_LIFETIMEBOUND, std::uint64_t size,
         const char *RELOCO_STATIC_STR name = nullptr) noexcept
      : ctx_(std::addressof(block)), ops_(reloco::static_ptr<const ops>::template of<s_ops<Block>>()), size_(size),
        name_(name) {}
  template <typename Block> device(const Block &&, std::uint64_t, const char * = nullptr) = delete;

  [[nodiscard]] constexpr explicit operator bool() const noexcept { return static_cast<bool>(ops_); }
  [[nodiscard]] constexpr std::uint64_t size() const noexcept { return size_; }
  [[nodiscard]] constexpr const char *name() const noexcept { return name_ != nullptr ? name_ : "?"; }

  /** @brief Forwards an access; `decode_error` when unbound. */
  [[nodiscard]] bus_status access(std::uint64_t offset, txn &t) const noexcept {
    return *this ? ops_->access(ctx_.get(), offset, t) : bus_status::decode_error;
  }

  /** @brief Resets the block if it supports it. */
  void reset() const noexcept {
    if (*this && ops_->reset != nullptr)
      ops_->reset(ctx_.get());
  }

private:
  struct ops {
    bus_status (*access)(const void *ctx, std::uint64_t offset, txn &t) noexcept;
    void (*reset)(const void *ctx) noexcept; ///< Null: nothing to reset.
  };

  template <typename Block> static void reset_entry(const void *c) noexcept {
    ::structo::detail::erased_as<Block>(c).reset();
  }
  template <typename Block> static constexpr auto reset_of() noexcept -> void (*)(const void *) noexcept {
    if constexpr (detail::has_reset<Block>::value)
      return &reset_entry<Block>;
    else
      return nullptr;
  }
  template <typename Block>
  static constexpr ops s_ops = {
      [](const void *c, std::uint64_t offset, txn &t) noexcept -> bus_status {
        return ::structo::detail::erased_as<Block>(c).access(offset, t);
      },
      reset_of<Block>(),
  };

  reloco::value_ptr<const void> ctx_{};
  reloco::static_ptr<const ops> ops_{};
  std::uint64_t size_ = 0;
  const char *name_ = nullptr;
};

} // namespace structo::sim
