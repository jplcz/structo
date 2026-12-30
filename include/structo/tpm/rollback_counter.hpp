// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file rollback_counter.hpp
 * @brief `structo::tpm::rollback_counter`: a number that only goes up, in a TPM's NV memory, for `boot/ab_loader.hpp`
 * to refuse old programs with (see `boot/rollback_counter.hpp`).
 *
 * @code
 * structo::tpm::rollback_counter counter(tpm, 0x0150'0001);
 * // ... the loader reads it, and advances it ...
 * RELOCO_RETURN_IF_ERROR(counter.lock());          // no program changes it until the next reset
 * RELOCO_RETURN_IF_ERROR(tpm.disable_platform());  // nor removes it
 * @endcode
 *
 * It belongs to the platform hierarchy, so the loader has to run before anybody closes that. The firmware of a PC does
 * so before it starts a boot loader: there, `advance_to` fails with `permission_denied`.
 */

#include <reloco/array.hpp>
#include <reloco/byte_cursor.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <structo/tpm/tpm2.hpp>

#include <cstdint>

namespace structo::tpm {

template <typename Transport> class RELOCO_POINTER rollback_counter {
public:
  /** @param index An NV index of the platform's, 0x0140'0000 to 0x017F'FFFF, that nothing else uses. */
  rollback_counter(tpm2<Transport> &tpm RELOCO_LIFETIMEBOUND, std::uint32_t index) noexcept
      : tpm_(tpm), index_(index) {}

  /** @brief 0 if it was never advanced. */
  [[nodiscard]] reloco::result<std::uint32_t> read() noexcept {
    reloco::array<std::byte, 4> v{};
    const auto r = tpm_.nv_read(index_, index_, v);
    if (!r && r.error() == reloco::error::not_found)
      return std::uint32_t{0};
    RELOCO_RETURN_IF_ERROR(r);
    return reloco::byte_reader(v).try_read_be<std::uint32_t>();
  }
  /** @brief Does nothing if it is there already. */
  [[nodiscard]] reloco::result<void> advance_to(std::uint32_t value) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t now, read());
    if (value <= now)
      return {};
    const auto made = tpm_.nv_define(platform, index_,
                                     nv::platform_write | nv::auth_read | nv::platform_read | nv::owner_read |
                                         nv::write_lock_until_reset | nv::no_lockout | nv::platform_create,
                                     4);
    if (!made && made.error() != reloco::error::already_exists)
      return made;
    reloco::array<std::byte, 4> v{};
    reloco::byte_writer to(v);
    RELOCO_RETURN_IF_ERROR(to.try_write_be(value));
    return tpm_.nv_write(platform, index_, v);
  }
  /** @brief No more changes until the next reset. Fine if it was never advanced. */
  [[nodiscard]] reloco::result<void> lock() noexcept {
    const auto r = tpm_.nv_lock(platform, index_);
    if (!r && r.error() == reloco::error::not_found)
      return {};
    return r;
  }

private:
  tpm2<Transport> &tpm_;
  std::uint32_t index_;
};

} // namespace structo::tpm
