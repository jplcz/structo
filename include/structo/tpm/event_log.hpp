// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file event_log.hpp
 * @brief Measured boot: `structo::tpm::measurer` hashes what is about to run into the PCRs, and writes down what it was
 * in a log that `event_log_reader` reads and checks against them. The format is the TCG's ("crypto agile", PC Client
 * Platform Firmware Profile), which UEFI, U-Boot and Linux have too.
 *
 * @code
 * structo::tpm::event_log log(log_memory);                   // 64 KiB, to be handed on to the kernel
 * RELOCO_RETURN_IF_ERROR(log.begin(banks));                  // or log.resume() for one that the firmware began
 * structo::tpm::measurer measure(tpm, log, banks);           // banks: tpm.active_banks()
 * RELOCO_RETURN_IF_ERROR(measure(8, structo::tpm::event::ipl, kernel_image, "kernel"));
 * RELOCO_RETURN_IF_ERROR(measure(9, structo::tpm::event::ipl, command_line, "command line"));
 * RELOCO_RETURN_IF_ERROR(measure.separate(8));               // before a program that is less trusted runs
 * @endcode
 *
 * Measure before you use: what was measured afterwards may have changed its own measurement. Linux finds the log by
 * `linux,sml-base` and `linux,sml-size` in the TPM's device tree node.
 *
 * @warning Without a `RELOCO_CRYPTO_*` macro, reloco's own code computes the hashes. It is NOT meant for security:
 * nobody reviewed it, and it is not hardened. Whatever needs to be secure must choose a proper crypto library instead
 * of that fallback (see reloco's `digest.hpp`).
 */

#include <reloco/array.hpp>
#include <reloco/byte_cursor.hpp>
#include <reloco/digest.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <structo/tpm/tpm2.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::tpm {

/** @brief Types of events. */
namespace event {
inline constexpr std::uint32_t post_code = 0x01;
inline constexpr std::uint32_t no_action = 0x03; ///< Was not measured.
inline constexpr std::uint32_t separator = 0x04;
inline constexpr std::uint32_t action = 0x05;
inline constexpr std::uint32_t event_tag = 0x06;
inline constexpr std::uint32_t ipl = 0x0D; ///< What a boot loader loads.
inline constexpr std::uint32_t ipl_data = 0x0E;
} // namespace event

/** @brief The banks that this can hash for. */
inline constexpr reloco::array<hash, 4> known_hashes{{hash::sha1, hash::sha256, hash::sha384, hash::sha512}};

namespace detail {
template <typename Hasher>
[[nodiscard]] RELOCO_NOINLINE reloco::result<void>
hash_into(reloco::span<const std::byte> a, reloco::span<const std::byte> b, reloco::span<std::byte> out) noexcept {
  Hasher h;
  RELOCO_ASSIGN_OR_RETURN(const auto digest, h.update(a).update(b).finish());
  out.copy_from(digest.as_span());
  return {};
}
/** Hashes @p a and @p b, one after the other, into the first bytes of @p out. */
[[nodiscard]] inline reloco::result<void> hash_into(hash h, reloco::span<const std::byte> a,
                                                    reloco::span<const std::byte> b,
                                                    reloco::span<std::byte> out) noexcept {
  switch (h) {
  case hash::sha1:
    return hash_into<reloco::sha1_hasher>(a, b, out.first(20));
  case hash::sha256:
    return hash_into<reloco::sha256_hasher>(a, b, out.first(32));
  case hash::sha384:
    return hash_into<reloco::sha384_hasher>(a, b, out.first(48));
  case hash::sha512:
    return hash_into<reloco::sha512_hasher>(a, b, out.first(64));
  }
  return reloco::unexpected(reloco::error::unsupported_operation);
}
} // namespace detail

/** @brief One event of a log. */
struct RELOCO_POINTER logged_event {
  std::uint32_t pcr = 0;
  std::uint32_t type = 0;
  reloco::span<const std::byte> digests{}; ///< Each with its algorithm before it, little-endian.
  reloco::span<const std::byte> data{};

  /** @brief The digest for one bank; empty if there is none. */
  [[nodiscard]] reloco::span<const std::byte> digest(hash bank) const noexcept {
    reloco::byte_reader in(digests);
    while (!in.at_end()) {
      const auto id = in.try_read_le<std::uint16_t>();
      if (!id)
        break;
      const auto d = in.try_read_bytes(digest_size(static_cast<hash>(*id)));
      if (!d)
        break;
      if (*id == static_cast<std::uint16_t>(bank))
        return *d;
    }
    return {};
  }
};

/** @brief Reads a log. Nobody vouches for it: `replay` and compare with the PCRs before you believe it. */
class RELOCO_POINTER event_log_reader {
public:
  /** @brief Reads the header, which says what banks there are. `invalid_argument` if it is another format. */
  [[nodiscard]] static reloco::result<event_log_reader>
  open(reloco::span<const std::byte> log RELOCO_LIFETIMEBOUND) noexcept {
    reloco::byte_reader in(log);
    RELOCO_RETURN_IF_ERROR(in.try_skip(4)); // PCR 0
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t type, in.try_read_le<std::uint32_t>());
    RELOCO_RETURN_IF_ERROR(in.try_skip(20));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t size, in.try_read_le<std::uint32_t>());
    RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader head, in.try_split(size));
    RELOCO_ASSIGN_OR_RETURN(const auto name, head.try_read_bytes(16));
    if (type != event::no_action ||
        reloco::string_view::from_bytes(name) != reloco::string_view("Spec ID Event03\0", 16))
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_RETURN_IF_ERROR(head.try_skip(4 + 4)); // the kind of platform, and versions
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t count, head.try_read_le<std::uint32_t>());
    event_log_reader r(in);
    for (std::uint32_t i = 0; i < count; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint16_t id, head.try_read_le<std::uint16_t>());
      RELOCO_ASSIGN_OR_RETURN(const std::uint16_t digest, head.try_read_le<std::uint16_t>());
      for (const hash h : known_hashes)
        if (static_cast<std::uint16_t>(h) == id && digest_size(h) == digest)
          r.banks_ |= bank_bit(h);
    }
    return r;
  }

  [[nodiscard]] std::uint32_t banks() const noexcept { return banks_; }
  /** @brief How many bytes were read. */
  [[nodiscard]] std::size_t position() const noexcept { return in_.position(); }

  /** @brief The next event into @p e; false after the last, which zeros or the end of the memory follow. */
  [[nodiscard]] reloco::result<bool> next(logged_event &e) noexcept {
    reloco::byte_reader in = in_;
    if (in.remaining() < 12)
      return false;
    RELOCO_ASSIGN_OR_RETURN(e.pcr, in.try_read_le<std::uint32_t>());
    RELOCO_ASSIGN_OR_RETURN(e.type, in.try_read_le<std::uint32_t>());
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t count, in.try_read_le<std::uint32_t>());
    if (count == 0 && e.type == 0 && e.pcr == 0)
      return false;
    const auto from = in.remaining_bytes();
    for (std::uint32_t i = 0; i < count; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint16_t id, in.try_read_le<std::uint16_t>());
      bool known = false;
      for (const hash h : known_hashes)
        known = known || static_cast<std::uint16_t>(h) == id;
      if (!known) // Its size is not known either.
        return reloco::unexpected(reloco::error::unsupported_operation);
      RELOCO_RETURN_IF_ERROR(in.try_skip(digest_size(static_cast<hash>(id))));
    }
    e.digests = from.first(from.size() - in.remaining());
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t size, in.try_read_le<std::uint32_t>());
    RELOCO_ASSIGN_OR_RETURN(e.data, in.try_read_bytes(size));
    in_ = in;
    return true;
  }

  /**
   * @brief What PCR @p pcr must be if the log is true, in @p out, which has the size of a digest. For the state after
   * an update, or to compare with `tpm2::read_pcr`.
   */
  [[nodiscard]] reloco::result<void> replay(unsigned pcr, hash bank, reloco::span<std::byte> out) const noexcept {
    if (out.size() != digest_size(bank))
      return reloco::unexpected(reloco::error::invalid_argument);
    for (std::byte &b : out)
      b = std::byte{0};
    event_log_reader rest = *this;
    logged_event e;
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const bool more, rest.next(e));
      if (!more)
        return {};
      if (e.pcr != pcr || e.type == event::no_action)
        continue;
      const auto digest = e.digest(bank);
      if (digest.empty())
        return reloco::unexpected(reloco::error::not_found);
      RELOCO_RETURN_IF_ERROR(detail::hash_into(bank, out, digest, out));
    }
  }

private:
  explicit event_log_reader(const reloco::byte_reader &in) noexcept : in_(in) {}

  reloco::byte_reader in_;
  std::uint32_t banks_ = 0;
};

/** @brief Writes a log into memory of the caller. */
class RELOCO_POINTER event_log {
public:
  explicit event_log(reloco::span<std::byte> memory RELOCO_LIFETIMEBOUND) noexcept : memory_(memory) {}

  /** @brief Begins a new log for these banks (`bank_bit`). The memory must be zeros after what is written. */
  [[nodiscard]] reloco::result<void> begin(std::uint32_t banks) noexcept {
    std::uint32_t count = 0;
    for (const hash h : known_hashes)
      count += (banks & bank_bit(h)) != 0 ? 1u : 0u;
    if (count == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    used_ = 0;
    RELOCO_RETURN_IF_ERROR(u32(0));
    RELOCO_RETURN_IF_ERROR(u32(event::no_action));
    const reloco::array<std::byte, 20> zeros{};
    RELOCO_RETURN_IF_ERROR(put(zeros));
    RELOCO_RETURN_IF_ERROR(u32(16 + 4 + 4 + 4 + 4 * count + 1));
    RELOCO_RETURN_IF_ERROR(put(reloco::string_view("Spec ID Event03\0", 16).as_bytes()));
    RELOCO_RETURN_IF_ERROR(u32(0));           // a client
    RELOCO_RETURN_IF_ERROR(u32(0x0200'0200)); // version 2.0, errata 0, numbers of 64 bits
    RELOCO_RETURN_IF_ERROR(u32(count));
    for (const hash h : known_hashes) {
      if ((banks & bank_bit(h)) == 0)
        continue;
      RELOCO_RETURN_IF_ERROR(u16(static_cast<std::uint16_t>(h)));
      RELOCO_RETURN_IF_ERROR(u16(static_cast<std::uint16_t>(digest_size(h))));
    }
    RELOCO_RETURN_IF_ERROR(put(zeros.as_span().first(1))); // nothing of the vendor
    banks_ = banks;
    return {};
  }
  /** @brief Goes on after the last event of the log that is in the memory. */
  [[nodiscard]] reloco::result<void> resume() noexcept {
    RELOCO_ASSIGN_OR_RETURN(auto r, event_log_reader::open(memory_));
    logged_event e;
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const bool more, r.next(e));
      if (!more)
        break;
    }
    banks_ = r.banks();
    used_ = r.position();
    return {};
  }

  [[nodiscard]] std::uint32_t banks() const noexcept { return banks_; }
  /** @brief What there is so far. */
  [[nodiscard]] reloco::span<const std::byte> bytes() const noexcept RELOCO_LIFETIMEBOUND {
    return memory_.first(used_);
  }

  /** @brief Whether an event with @p data bytes still fits. */
  [[nodiscard]] bool fits(std::size_t data) const noexcept {
    std::size_t n = 4 + 4 + 4 + 4;
    for (const hash h : known_hashes)
      n += (banks_ & bank_bit(h)) != 0 ? 2 + digest_size(h) : 0;
    return memory_.size() - used_ >= n && memory_.size() - used_ - n >= data;
  }

  // For `measurer`: the parts of an event in this order, a digest for each bank.
  [[nodiscard]] reloco::result<void> open_event(std::uint32_t pcr, std::uint32_t type) noexcept {
    std::uint32_t count = 0;
    for (const hash h : known_hashes)
      count += (banks_ & bank_bit(h)) != 0 ? 1u : 0u;
    RELOCO_RETURN_IF_ERROR(u32(pcr));
    RELOCO_RETURN_IF_ERROR(u32(type));
    return u32(count);
  }
  [[nodiscard]] reloco::result<void> add_digest(hash h, reloco::span<const std::byte> digest) noexcept {
    RELOCO_RETURN_IF_ERROR(u16(static_cast<std::uint16_t>(h)));
    return put(digest);
  }
  [[nodiscard]] reloco::result<void> close_event(reloco::span<const std::byte> data) noexcept {
    RELOCO_RETURN_IF_ERROR(u32(static_cast<std::uint32_t>(data.size())));
    return put(data);
  }

private:
  [[nodiscard]] reloco::result<void> put(reloco::span<const std::byte> bytes) noexcept {
    if (bytes.size() > memory_.size() - used_)
      return reloco::unexpected(reloco::error::no_space);
    memory_.subspan(used_, bytes.size()).copy_from(bytes);
    used_ += bytes.size();
    return {};
  }
  [[nodiscard]] reloco::result<void> u16(std::uint16_t v) noexcept {
    const reloco::array<std::byte, 2> le{static_cast<std::byte>(v & 0xFF), static_cast<std::byte>(v >> 8)};
    return put(le);
  }
  [[nodiscard]] reloco::result<void> u32(std::uint32_t v) noexcept {
    RELOCO_RETURN_IF_ERROR(u16(static_cast<std::uint16_t>(v & 0xFFFF)));
    return u16(static_cast<std::uint16_t>(v >> 16));
  }

  reloco::span<std::byte> memory_;
  std::size_t used_ = 0;
  std::uint32_t banks_ = 0;
};

/** @brief Measures into the PCRs and the log. */
template <typename Transport> class RELOCO_POINTER measurer {
public:
  /** @param banks `tpm2::active_banks()`: those that the log does not have, or that cannot be hashed for, are an
   * error, because anything could be claimed about them. */
  measurer(tpm2<Transport> &tpm RELOCO_LIFETIMEBOUND, event_log &log RELOCO_LIFETIMEBOUND, std::uint32_t banks) noexcept
      : tpm_(tpm), log_(log), banks_(banks) {}

  /**
   * @brief Extends PCR @p pcr with the hash of @p data, in all banks, and logs that with @p description. Do not go on
   * if it fails: `no_space` means that nothing was measured because the log is full.
   */
  [[nodiscard]] reloco::result<void> operator()(unsigned pcr, std::uint32_t type, reloco::span<const std::byte> data,
                                                reloco::string_view description) noexcept {
    return measure(pcr, type, data, description.as_bytes());
  }
  /** @brief Marks the end of what the firmware or loader measured in @p pcr, so that nobody can add to that. */
  [[nodiscard]] reloco::result<void> separate(unsigned pcr) noexcept {
    const reloco::array<std::byte, 4> zeros{};
    return measure(pcr, event::separator, zeros, zeros);
  }

private:
  [[nodiscard]] reloco::result<void> measure(unsigned pcr, std::uint32_t type, reloco::span<const std::byte> data,
                                             reloco::span<const std::byte> logged) noexcept {
    if (banks_ == 0 || banks_ != log_.banks())
      return reloco::unexpected(reloco::error::unsupported_operation);
    if (!log_.fits(logged.size()))
      return reloco::unexpected(reloco::error::no_space);
    RELOCO_RETURN_IF_ERROR(log_.open_event(pcr, type));
    for (const hash h : known_hashes) {
      if ((banks_ & bank_bit(h)) == 0)
        continue;
      reloco::array<std::byte, 64> digest{};
      const auto used = digest.as_span().first(digest_size(h));
      RELOCO_RETURN_IF_ERROR(detail::hash_into(h, data, {}, used));
      RELOCO_RETURN_IF_ERROR(tpm_.extend(pcr, h, used));
      RELOCO_RETURN_IF_ERROR(log_.add_digest(h, used));
    }
    return log_.close_event(logged);
  }

  tpm2<Transport> &tpm_;
  event_log &log_;
  std::uint32_t banks_;
};

} // namespace structo::tpm
