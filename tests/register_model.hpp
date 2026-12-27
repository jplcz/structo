// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// The registers of a simulated controller: `Model` has `read(address)` and `write(address, value)`, and says which
// width its registers have.

#include <structo/io_space_ref.hpp>

#include <reloco/cell.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>

#include <cstdint>
#include <type_traits>

/** A clock that goes on with every look at it. */
struct ticking_env {
  reloco::cell<std::uint64_t> time{0};
  std::uint64_t now_ms() const noexcept {
    time.set(time.get() + 1);
    return time.get();
  }
  void relax() const noexcept {}
};

template <typename Model> struct register_model {
  Model model{};
  unsigned mistakes = 0; ///< Accesses of another width.

  template <typename T> reloco::result<T> read(std::uint64_t a) {
    mistakes += std::is_same_v<T, typename Model::word> ? 0 : 1;
    return static_cast<T>(model.read(a));
  }
  template <typename T> reloco::result<void> write(std::uint64_t a, T v) {
    mistakes += std::is_same_v<T, typename Model::word> ? 0 : 1;
    model.write(a, static_cast<std::uint32_t>(v));
    return {};
  }
};

template <typename Model> struct structo::io_space_traits<register_model<Model>> {
  using regs = register_model<Model>;
  static reloco::result<std::uint8_t> read8(regs &r, std::uint64_t a) noexcept {
    return r.template read<std::uint8_t>(a);
  }
  static reloco::result<std::uint16_t> read16(regs &r, std::uint64_t a) noexcept {
    return r.template read<std::uint16_t>(a);
  }
  static reloco::result<std::uint32_t> read32(regs &r, std::uint64_t a) noexcept {
    return r.template read<std::uint32_t>(a);
  }
  static reloco::result<std::uint64_t> read64(regs &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  static reloco::result<void> write8(regs &r, std::uint64_t a, std::uint8_t v) noexcept { return r.write(a, v); }
  static reloco::result<void> write16(regs &r, std::uint64_t a, std::uint16_t v) noexcept { return r.write(a, v); }
  static reloco::result<void> write32(regs &r, std::uint64_t a, std::uint32_t v) noexcept { return r.write(a, v); }
  static reloco::result<void> write64(regs &, std::uint64_t, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
};
