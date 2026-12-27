// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file register_window.hpp
 * @brief `structo::hw::detail::register_window`: registers of one width, and waiting for them. For the drivers here.
 */

#include <structo/io_address.hpp>
#include <structo/io_space_ref.hpp>

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>

#include <cstdint>

namespace structo::hw::detail {

template <typename Word, typename Env, typename Space> class RELOCO_POINTER register_window {
public:
  register_window(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND) noexcept
      : regs_(regs), env_(env) {}

  [[nodiscard]] const Env &env() const noexcept { return env_; }

  [[nodiscard]] reloco::result<Word> get(std::uint64_t reg) const noexcept {
    return regs_.read(io_address<Word, Space>{reg});
  }
  [[nodiscard]] reloco::result<void> put(std::uint64_t reg, std::uint32_t v) const noexcept {
    return regs_.write(io_address<Word, Space>{reg}, static_cast<Word>(v));
  }

  /** @brief Waits until `done(value of reg)`; returns the register. */
  template <typename Done>
  [[nodiscard]] reloco::result<Word> wait(std::uint64_t reg, const Done &done,
                                          std::uint32_t timeout_ms) const noexcept {
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      const bool late = env_.now_ms() - start > timeout_ms;
      RELOCO_ASSIGN_OR_RETURN(const Word v, get(reg));
      if (done(std::uint32_t{v}))
        return v;
      if (late)
        return reloco::unexpected(reloco::error::timed_out);
      env_.relax();
    }
  }

private:
  io_space_ref<Space> regs_;
  const Env &env_;
};

} // namespace structo::hw::detail
