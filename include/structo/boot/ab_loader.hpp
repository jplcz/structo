// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file ab_loader.hpp
 * @brief `structo::boot::ab_loader`: a boot loader that chooses between two copies of a program, goes back if the newer
 * one does not work, and never starts one with a security hole that was fixed.
 *
 * The two slots, their format, and downloading are `reloco/firmware_update.hpp`; read that first. This adds
 *
 * - **rollback protection**: programs older than what a `rollback_counter.hpp` says are refused, even though the maker
 *   signed them once;
 * - **loading**: `load()` copies the program to RAM and checks the copy, so that nobody can change it in between.
 *
 * @code
 * reloco::firmware_layout layout = ...;              // the same as in the program
 * reloco::ed25519_verifier maker(built_in_key);
 * boot::otp_rollback_counter counter(otp, 0x40, 4);  // 32 steps, two copies
 *
 * boot::ab_loader loader(flash, layout, maker, counter);
 * auto image = loader.choose(work);                  // result<reloco::firmware_image>
 * if (!image) enter_recovery();                      // serial download, USB disk, ...
 * auto program = loader.load(*image, ram);           // or run it in place: flash_base + image->at
 * start_watchdog();                                  // resets a program that hangs: this counts as a failed trial
 * RELOCO_UNSAFE("signed, and copied to where it was linked for") {
 *   boot::start_image(*program, image->slot, 0);     // boot/start_image.hpp
 * }
 * @endcode
 *
 * The program calls `confirm(slot)` of `reloco::firmware_slots` when it has shown that it works. Until then, the older
 * one stays available; the counter goes up at the first start after it.
 *
 * ### Epochs
 * The counter does not hold the version but its upper bits, the *epoch*: `version >> epoch_shift`. Raise the epoch only
 * in a version that fixes a security hole. Then the owner of a device can go back to any version since the last such
 * fix, and fuses last. With `epoch_shift` 0, every version counts.
 *
 * Once a version with a higher epoch is confirmed and was started again, the other slot has nothing to go back to
 * until the next update. If the one that is left is damaged, `choose()` says `not_found`: have a way to recover.
 *
 * @warning All of this is worth as much as the `Verifier`: reloco's own signature code, which it falls back to
 * without a crypto library, is NOT meant for security. See `reloco/signature.hpp` for how to choose a library. The boot
 * loader itself must be protected as well: by ROM that checks it, or in write-protected memory.
 */

#include <reloco/array.hpp>
#include <reloco/constant_time.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/digest.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/firmware_update.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::boot {

/** @brief A `Verifier` for `reloco::firmware_slots` that also refuses headers below an epoch. */
template <typename Verifier> class RELOCO_POINTER rollback_verifier {
public:
  rollback_verifier(Verifier &verifier RELOCO_LIFETIMEBOUND, std::uint32_t minimum, unsigned epoch_shift) noexcept
      : verifier_(verifier), minimum_(minimum), epoch_shift_(epoch_shift) {}

  template <typename Signature>
  [[nodiscard]] reloco::result<void> verify(reloco::span<const std::byte> header, const Signature &signature) noexcept {
    // As reloco::read_firmware_header() has it: a magic number, the product, the version.
    if (header.size() < 12)
      return reloco::unexpected(reloco::error::security_violation);
    std::uint32_t version = 0;
    for (std::size_t i = 4; i-- != 0;)
      version = (version << 8) | std::to_integer<std::uint32_t>(header[8 + i]);
    if ((version >> epoch_shift_) < minimum_)
      return reloco::unexpected(reloco::error::security_violation);
    return verifier_.verify(header, signature);
  }

private:
  Verifier &verifier_;
  std::uint32_t minimum_;
  unsigned epoch_shift_;
};

/**
 * @brief Chooses, checks and loads a program; see the file comment.
 *
 * `Flash` and `Verifier` are those of `reloco::firmware_slots`, `Counter` is one of `rollback_counter.hpp`.
 */
template <typename Flash, typename Verifier, typename Counter> class RELOCO_POINTER ab_loader {
public:
  static constexpr unsigned default_epoch_shift = 24;

  ab_loader(Flash &flash RELOCO_LIFETIMEBOUND, const reloco::firmware_layout &layout,
            Verifier &verifier RELOCO_LIFETIMEBOUND, Counter &counter RELOCO_LIFETIMEBOUND,
            unsigned epoch_shift = default_epoch_shift) noexcept
      : flash_(flash), verifier_(verifier), counter_(counter), layout_(layout), epoch_shift_(epoch_shift) {
    RELOCO_ASSERT(epoch_shift < 32, "ab_loader: a version has 32 bits");
  }

  /**
   * @brief The program to start: `reloco::firmware_slots::choose()` among those that are not too old. Counts a trial if
   * it is not confirmed, and advances the counter if it is.
   *
   * Fails if the counter cannot be read. If it cannot be advanced, the program is chosen nevertheless, and
   * `counter_error()` tells: refusing would leave nothing to start.
   */
  [[nodiscard]] reloco::result<reloco::firmware_image> choose(reloco::span<std::byte> work) noexcept {
    counter_error_.reset();
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t minimum, counter_.read());
    rollback_verifier<Verifier> guard(verifier_, minimum, epoch_shift_);
    reloco::firmware_slots<flash_handle, rollback_verifier<Verifier>> slots(flash_handle(flash_), layout_, guard);
    RELOCO_ASSIGN_OR_RETURN(const reloco::firmware_image image, slots.choose(work));
    const std::uint32_t epoch = image.info.version >> epoch_shift_;
    if (image.confirmed && epoch > minimum)
      if (const auto r = counter_.advance_to(epoch); !r)
        counter_error_ = r.error();
    return image;
  }

  /** @brief Why the last `choose()` could not advance the counter: old programs are not refused as they should be. */
  [[nodiscard]] reloco::optional<reloco::error> counter_error() const noexcept { return counter_error_; }

  /**
   * @brief Copies the program that `choose()` returned to @p to, and checks what is there now. Returns the part of
   * @p to that it takes. `file_too_large` if there is no room, `security_violation` if it changed since.
   */
  [[nodiscard]] reloco::result<reloco::span<const std::byte>>
  load(const reloco::firmware_image &image, reloco::span<std::byte> to RELOCO_LIFETIMEBOUND) noexcept {
    if (image.info.size > to.size())
      return reloco::unexpected(reloco::error::file_too_large);
    const reloco::span<std::byte> program = to.first(image.info.size);
    RELOCO_RETURN_IF_ERROR(flash_.read(image.at, program));
    RELOCO_ASSIGN_OR_RETURN(const reloco::sha256_digest digest, reloco::sha256(program));
    if (!reloco::ct_eq(digest.as_span(), image.info.digest.as_span()).declassify())
      return reloco::unexpected(reloco::error::security_violation);
    return reloco::span<const std::byte>(program);
  }

private:
  /** `firmware_slots` owns its flash; this lends it ours. */
  class RELOCO_POINTER flash_handle {
  public:
    explicit flash_handle(Flash &flash RELOCO_LIFETIMEBOUND) noexcept : flash_(flash) {}
    [[nodiscard]] reloco::flash_geometry geometry() const noexcept { return flash_.geometry(); }
    [[nodiscard]] reloco::result<void> read(std::size_t at, reloco::span<std::byte> out) noexcept {
      return flash_.read(at, out);
    }
    [[nodiscard]] reloco::result<void> program(std::size_t at, reloco::span<const std::byte> data) noexcept {
      return flash_.program(at, data);
    }
    [[nodiscard]] reloco::result<void> erase(std::size_t sector) noexcept { return flash_.erase(sector); }

  private:
    Flash &flash_;
  };

  Flash &flash_;
  Verifier &verifier_;
  Counter &counter_;
  reloco::firmware_layout layout_;
  unsigned epoch_shift_;
  reloco::optional<reloco::error> counter_error_{};
};

} // namespace structo::boot
