// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file rollback_counter.hpp
 * @brief Numbers that only go up, in memory an attacker cannot write back: what `ab_loader.hpp` refuses old programs
 * with.
 *
 * | Counter | Where | Steps |
 * |---|---|---|
 * | `otp_rollback_counter` | fuses, through `hw::otp_storage_ref` | as many as there are bits for it |
 * | `rpmb_rollback_counter` | the RPMB of an eMMC or UFS, through `hw::rpmb` | 2^32 |
 * | `tpm::rollback_counter` | a TPM 2.0 (`tpm/rollback_counter.hpp`) | 2^64 |
 *
 * Anything else, such as a TPM or a secure element, needs these two functions:
 *
 * @code
 * struct my_counter {
 *   reloco::result<std::uint32_t> read() noexcept;               // 0 if it was never advanced
 *   reloco::result<void> advance_to(std::uint32_t value) noexcept; // does nothing if it is there already
 * };
 * @endcode
 *
 * A counter in ordinary flash or on a disk protects from nothing: who can put the old program back can put the old
 * number back as well.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/hw/otp_storage.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::boot {

/**
 * @brief A counter that burns one more fuse for each step: its value is the number of the highest bit that is set.
 *
 * It takes `copies * bytes` bytes of the storage from `offset` on, which nothing else may use, and counts to
 * `8 * bytes`. A bit counts if it is set in any copy, so a fuse that does not take, or that is lost later, does no
 * harm with two copies.
 *
 * After the boot loader has advanced it, lock the fuses until the next reset if the hardware can: a program could
 * otherwise burn all of them, and nothing would start any more.
 */
class RELOCO_POINTER otp_rollback_counter {
public:
  otp_rollback_counter(hw::otp_storage_ref otp RELOCO_LIFETIMEBOUND, std::size_t offset, std::size_t bytes,
                       std::size_t copies = 2) noexcept
      : otp_(otp), offset_(offset), bytes_(bytes), copies_(copies) {}

  /** @brief The highest value there can be. */
  [[nodiscard]] std::uint32_t limit() const noexcept { return static_cast<std::uint32_t>(8 * bytes_); }

  [[nodiscard]] reloco::result<std::uint32_t> read() const noexcept {
    if (bytes_ == 0 || bytes_ > (std::size_t{1} << 28) || copies_ == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    for (std::size_t i = bytes_; i-- != 0;) {
      unsigned bits = 0;
      for (std::size_t copy = 0; copy < copies_; ++copy) {
        RELOCO_ASSIGN_OR_RETURN(const unsigned b, byte_at(copy, i));
        bits |= b;
      }
      for (unsigned bit = 8; bit-- != 0;)
        if ((bits & (1u << bit)) != 0)
          return static_cast<std::uint32_t>(8 * i + bit + 1);
    }
    return std::uint32_t{0};
  }

  /** @brief `no_space` above `limit()`, `io_error` if the fuses did not take. */
  [[nodiscard]] reloco::result<void> advance_to(std::uint32_t value) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t now, read());
    if (value <= now)
      return {};
    if (value > limit())
      return reloco::unexpected(reloco::error::no_space);
    // The highest bit is the last: a loss of power before that leaves a lower value.
    for (std::size_t i = now / 8; i <= (value - 1) / 8; ++i) {
      const unsigned wanted = i < value / 8 ? 0xFFu : (1u << (value % 8)) - 1u;
      for (std::size_t copy = 0; copy < copies_; ++copy) {
        RELOCO_ASSIGN_OR_RETURN(const unsigned there, byte_at(copy, i));
        if ((wanted & ~there) == 0)
          continue;
        const reloco::array<std::byte, 1> bits{static_cast<std::byte>(wanted & ~there)};
        RELOCO_RETURN_IF_ERROR(otp_.try_program(offset_ + copy * bytes_ + i, bits));
      }
    }
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t after, read());
    return after == value ? reloco::result<void>() : reloco::unexpected(reloco::error::io_error);
  }

private:
  [[nodiscard]] reloco::result<unsigned> byte_at(std::size_t copy, std::size_t i) const noexcept {
    reloco::array<std::byte, 1> out{};
    RELOCO_RETURN_IF_ERROR(otp_.try_read(offset_ + copy * bytes_ + i, out));
    return std::to_integer<unsigned>(out[0]);
  }

  hw::otp_storage_ref otp_;
  std::size_t offset_;
  std::size_t bytes_;
  std::size_t copies_;
};

/**
 * @brief A counter in one block of an RPMB (`hw/rpmb.hpp`), which nothing else may use.
 *
 * It is worth as much as the RPMB key is hidden: only the boot loader may have it, or whoever has it asks the boot
 * loader's side (a secure monitor, for example) to advance the counter.
 */
template <typename Rpmb> class RELOCO_POINTER rpmb_rollback_counter {
public:
  rpmb_rollback_counter(Rpmb &rpmb RELOCO_LIFETIMEBOUND, std::uint16_t block) noexcept : rpmb_(rpmb), block_(block) {}

  /** @brief `bad_message` if the block has something else. */
  [[nodiscard]] reloco::result<std::uint32_t> read() noexcept {
    RELOCO_RETURN_IF_ERROR(rpmb_.read(block_, data_));
    const std::uint32_t found = word(0);
    std::uint32_t rest = 0;
    for (std::size_t i = 8; i < data_.size(); ++i)
      rest |= std::to_integer<std::uint32_t>(data_[i]);
    if (rest != 0 || (found != magic && (found != 0 || word(4) != 0))) // a new RPMB is all zeros
      return reloco::unexpected(reloco::error::bad_message);
    return word(4);
  }

  [[nodiscard]] reloco::result<void> advance_to(std::uint32_t value) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t now, read());
    if (value <= now)
      return {};
    data_.fill(std::byte{0});
    put(0, magic);
    put(4, value);
    return rpmb_.write(block_, data_);
  }

private:
  static constexpr std::uint32_t magic = 0x4B42'4C52; // "RLBK"

  [[nodiscard]] std::uint32_t word(std::size_t at) const noexcept {
    std::uint32_t v = 0;
    for (std::size_t i = 4; i-- != 0;)
      v = (v << 8) | std::to_integer<std::uint32_t>(data_[at + i]);
    return v;
  }
  void put(std::size_t at, std::uint32_t v) noexcept {
    for (std::size_t i = 0; i < 4; ++i, v >>= 8)
      data_[at + i] = static_cast<std::byte>(v & 0xFF);
  }

  Rpmb &rpmb_;
  std::uint16_t block_;
  reloco::array<std::byte, 256> data_{};
};

} // namespace structo::boot
