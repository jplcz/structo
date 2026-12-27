// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board.hpp
 * @brief What the driver tests share: the check report, the PCI devices `main.cpp` found and placed, interrupts by
 * MSI through the GIC's ITS, and time. The MMU is off, so CPU, bus and physical addresses are the same.
 */

#include "runtime.hpp"

#include <structo/mmio_space.hpp>
#include <structo/pci/enumerate.hpp>
#include <structo/pci/function.hpp>

#include <reloco/array.hpp>
#include <reloco/external_vector.hpp>
#include <reloco/optional.hpp>

#include <cstdint>

namespace board {

/** @brief Prints and counts one check. Returns @p ok. */
bool check(bool ok, const char *what) noexcept;

/** @brief The configuration space of the PCI host. */
structo::pci::config_ref config() noexcept;
/** @brief The devices found, with their BARs assigned. */
const reloco::external_vector<structo::pci::device> &devices() noexcept;
/** @brief The first device with this vendor and device ID, or null. */
const structo::pci::device *find(std::uint16_t vendor, std::uint16_t device) noexcept;
/** @brief The first device of class @p code (see `pci::class_code`), or null. */
const structo::pci::device *find_class(std::uint32_t code) noexcept;

/** @brief The registers at @p address. */
inline structo::mmio_space_backend map(std::uint64_t address, std::uint64_t size) noexcept {
  return structo::mmio_space_backend(reinterpret_cast<volatile void *>(static_cast<std::uintptr_t>(address)),
                                     static_cast<std::size_t>(size));
}

/** @brief Counters the interrupts of the MSI vectors bump. */
inline constexpr unsigned max_vectors = 32;
extern volatile std::uint32_t vector_hits[max_vectors];

/** @brief @p events consecutive MSI vectors for the function @p where. */
struct msi_block {
  unsigned first = 0;                  ///< Index in `vector_hits` of event 0.
  structo::pci::msi_message message{}; ///< Event n is `message.data + n`.
};
/** @brief Maps @p events (at most 8) of @p where to interrupts through the ITS. */
reloco::optional<msi_block> allocate_msi(structo::pci::address where, unsigned events) noexcept;

/** @brief Milliseconds since boot. */
std::uint32_t now_ms() noexcept;
/** @brief Waits up to @p ms milliseconds for @p done to return true. */
template <typename F> bool wait_until(F &&done, std::uint32_t ms = 1000) noexcept {
  const std::uint32_t start = now_ms();
  while (now_ms() - start < ms)
    if (done())
      return true;
  return done();
}

} // namespace board
