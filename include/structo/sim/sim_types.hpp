// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file sim_types.hpp
 * @brief Shared value types of the hardware block simulator framework (`structo::sim`): bus transactions,
 * security states and status codes. See docs/sim.md.
 *
 * The whole framework is freestanding: no allocation, no exceptions, no libc. Callbacks are borrowed callables
 * (`reloco::function_ref`), and blocks are shared (`&self`): their state lives in cells.
 */

#include <reloco/lifetime.hpp>

#include <cstdint>

namespace structo::sim {

/** @brief Security state of a bus initiator (TrustZone/CCA-style). Fabric filters may use it; blocks may ignore it. */
enum class security_state : std::uint8_t {
  secure = 0,
  non_secure = 1,
  realm = 2,
  root = 3,
};

/** @brief Outcome of a bus transaction. */
enum class bus_status : std::uint8_t {
  ok,
  decode_error, ///< No device mapped at the address.
  denied,       ///< A fabric filter rejected the transaction.
  bad_access,   ///< Unsupported size/alignment, or the device rejected the access.
};

/** @brief One bus transaction of 1, 2, 4 or 8 bytes. For reads `data` is the result; for writes the value. */
struct txn {
  std::uint64_t address = 0;
  std::uint64_t data = 0;
  std::uint8_t size = 4;
  bool write = false;
  security_state state = security_state::secure;
  std::uint16_t master = 0; ///< Free-form initiator id (CPU number, DMA channel, ...).
};

/** @brief Whether @p size is a legal access size. */
[[nodiscard]] constexpr bool valid_access_size(unsigned size) noexcept {
  return size == 1 || size == 2 || size == 4 || size == 8;
}

/** @brief Mask covering the low @p size bytes (`size` must be valid). */
[[nodiscard]] constexpr std::uint64_t size_mask(unsigned size) noexcept {
  return size >= 8 ? ~std::uint64_t{0} : ((std::uint64_t{1} << (size * 8u)) - 1u);
}

} // namespace structo::sim
