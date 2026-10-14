// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file bus_io_space.hpp
 * @brief `structo::sim::bus_io_space<Bus>`: an `io_space_traits` backend that issues accesses on a simulator
 * `bus` (or anything with the same `read`/`write` interface), as a fixed initiator. This is how an unmodified
 * driver written against `io_space_ref<device_io_space>` -- e.g. `structo::arch::arm::tzasc400` or `tzpc` -- runs
 * against simulated hardware instead of real MMIO, for example inside a QEMU pseudo-driver or a host test.
 *
 * Addresses given to the io-space are **bus addresses**; a driver bound with `base` = the register page's bus
 * address therefore works directly. Bus failures map to `reloco::error`: `decode_error` -> `not_found`,
 * `denied` -> `permission_denied`, `bad_access` -> `invalid_argument`.
 *
 * @code
 * structo::sim::tzpc pc;
 * structo::sim::bus<4, 2> bus;
 * (void)bus.try_map(0x0a00'0000, pc.registers());                   // TZPC page at 0x0a00'0000
 *
 * // The initiator: secure world, master id 0 (what the secure-world driver would be on hardware).
 * structo::sim::bus_io_space<structo::sim::bus<4, 2>> secure_port(bus, structo::sim::security_state::secure, 0);
 * structo::io_space_ref<structo::device_io_space> regs(secure_port);
 * structo::arch::arm::tzpc driver(regs, 0x0a00'0000);               // base = the page's bus address
 * (void)driver.try_set_non_secure(5);
 * @endcode
 */

#include "../io_space_ref.hpp"
#include "sim_types.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/value_ref.hpp>

#include <cstdint>

namespace structo::sim {

/** @brief Backend issuing every access on @p Bus with a fixed security state and master id. */
template <typename Bus> class RELOCO_POINTER bus_io_space {
public:
  explicit bus_io_space(Bus &bus RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS,
               security_state state = security_state::secure, std::uint16_t master = 0) noexcept
      : bus_(bus), state_(state), master_(master) {}

  /** @brief Changes the initiator identity used by subsequent accesses. */
  void set_initiator(security_state state, std::uint16_t master) noexcept {
    state_ = state;
    master_ = master;
  }

  [[nodiscard]] reloco::result<std::uint64_t> read(std::uint64_t addr, unsigned size) noexcept {
    const auto r = bus_->read(addr, size, state_, master_);
    if (r.status != bus_status::ok)
      return reloco::unexpected(map(r.status));
    return r.value;
  }

  [[nodiscard]] reloco::result<void> write(std::uint64_t addr, unsigned size, std::uint64_t value) noexcept {
    const auto st = bus_->write(addr, size, value, state_, master_);
    if (st != bus_status::ok)
      return reloco::unexpected(map(st));
    return {};
  }

private:
  [[nodiscard]] static constexpr reloco::error map(bus_status s) noexcept {
    switch (s) {
    case bus_status::decode_error:
      return reloco::error::not_found;
    case bus_status::denied:
      return reloco::error::permission_denied;
    case bus_status::ok:
    case bus_status::bad_access:
      break;
    }
    return reloco::error::invalid_argument;
  }

  reloco::value_ref<Bus> bus_;
  security_state state_;
  std::uint16_t master_;
};

} // namespace structo::sim

namespace structo {

template <typename Bus> struct io_space_traits<sim::bus_io_space<Bus>> {
  using backend = sim::bus_io_space<Bus>;

  [[nodiscard]] static reloco::result<std::uint8_t> read8(backend &b, std::uint64_t addr) noexcept {
    return narrow<std::uint8_t>(b.read(addr, 1));
  }
  [[nodiscard]] static reloco::result<std::uint16_t> read16(backend &b, std::uint64_t addr) noexcept {
    return narrow<std::uint16_t>(b.read(addr, 2));
  }
  [[nodiscard]] static reloco::result<std::uint32_t> read32(backend &b, std::uint64_t addr) noexcept {
    return narrow<std::uint32_t>(b.read(addr, 4));
  }
  [[nodiscard]] static reloco::result<std::uint64_t> read64(backend &b, std::uint64_t addr) noexcept {
    return b.read(addr, 8);
  }
  [[nodiscard]] static reloco::result<void> write8(backend &b, std::uint64_t addr, std::uint8_t v) noexcept {
    return b.write(addr, 1, v);
  }
  [[nodiscard]] static reloco::result<void> write16(backend &b, std::uint64_t addr, std::uint16_t v) noexcept {
    return b.write(addr, 2, v);
  }
  [[nodiscard]] static reloco::result<void> write32(backend &b, std::uint64_t addr, std::uint32_t v) noexcept {
    return b.write(addr, 4, v);
  }
  [[nodiscard]] static reloco::result<void> write64(backend &b, std::uint64_t addr, std::uint64_t v) noexcept {
    return b.write(addr, 8, v);
  }

private:
  template <typename T> [[nodiscard]] static reloco::result<T> narrow(const reloco::result<std::uint64_t> &r) noexcept {
    if (!r)
      return reloco::unexpected(r.error());
    return static_cast<T>(*r & static_cast<std::uint64_t>(static_cast<T>(~T{0})));
  }
};

} // namespace structo
