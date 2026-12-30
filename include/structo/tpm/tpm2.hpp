// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file tpm2.hpp
 * @brief `structo::tpm::tpm2<Transport>`: the commands of a TPM 2.0 that a boot loader or kernel needs: measuring into
 * the PCRs, random numbers, NV memory, keys and policies.
 *
 * @code
 * structo::tpm::tpm2 tpm(fifo, buffer);                       // tis.hpp or crb.hpp, and 1 KiB of memory
 * RELOCO_RETURN_IF_ERROR(tpm.startup());                      // if no firmware before did it
 * RELOCO_RETURN_IF_ERROR(tpm.self_test());
 * RELOCO_RETURN_IF_ERROR(tpm.random(seed));
 * RELOCO_RETURN_IF_ERROR(tpm.extend(8, structo::tpm::hash::sha256, *reloco::sha256(kernel)));
 * @endcode
 *
 * `event_log.hpp` measures into all banks and keeps the log that goes with it; `seal.hpp` keeps a key that only an
 * unchanged system gets back; `rollback_counter.hpp` refuses old programs.
 *
 * What a TPM answers with is one of reloco's errors here, and `last_code()` has the TPM's own:
 *
 * - `permission_denied`: a policy, a password or an attribute does not allow it, or the TPM is locked after too many
 *   wrong PINs.
 * - `not_found`: there is no such object or NV index, or nothing was written to it yet.
 * - `already_exists`: the NV index does.
 * - `not_initialized`: `startup()` is missing.
 * - `unsupported_operation`: the TPM does not have the command or the algorithm.
 * - `security_violation`: something was changed on the way or on the disk.
 * - `no_space`: the TPM has no room for another object, session or NV index.
 * - `invalid_argument`, `io_error`: everything else.
 */

#include <reloco/array.hpp>
#include <reloco/byte_cursor.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <initializer_list>

namespace structo::tpm {

/** @brief TCG algorithm numbers: also the names of the PCR banks. */
enum class hash : std::uint16_t { sha1 = 0x0004, sha256 = 0x000B, sha384 = 0x000C, sha512 = 0x000D };

[[nodiscard]] constexpr std::size_t digest_size(hash h) noexcept {
  return h == hash::sha1 ? 20 : h == hash::sha256 ? 32 : h == hash::sha384 ? 48 : 64;
}

/** @brief A set of PCRs, 0 to 23: bit n is PCR n. */
struct pcr_set {
  std::uint32_t bits = 0;

  [[nodiscard]] static constexpr pcr_set of(std::initializer_list<unsigned> numbers) noexcept {
    pcr_set s;
    for (const unsigned n : numbers)
      s.bits |= n < 24 ? 1u << n : 0;
    return s;
  }
};

/** @brief An object or session in the TPM, or a hierarchy. */
using handle = std::uint32_t;
inline constexpr handle owner = 0x4000'0001;
inline constexpr handle null_hierarchy = 0x4000'0007; ///< Its keys are others after each reset.
inline constexpr handle endorsement = 0x4000'000B;
/** @brief The firmware's. What the firmware leaves to nobody else, `disable_platform` closes until the next reset. */
inline constexpr handle platform = 0x4000'000C;
/** @brief Where the storage root key is by convention, if somebody made it persistent. */
inline constexpr handle storage_root_key = 0x8100'0001;

/** @brief Attributes of an NV index (`TPMA_NV`). */
namespace nv {
inline constexpr std::uint32_t platform_write = 1u << 0;
inline constexpr std::uint32_t owner_write = 1u << 1;
inline constexpr std::uint32_t auth_write = 1u << 2; ///< Everybody here: the password is empty.
inline constexpr std::uint32_t counter = 1u << 4;    ///< Can only be incremented.
inline constexpr std::uint32_t write_once = 1u << 13;
inline constexpr std::uint32_t write_lock_until_reset = 1u << 14; ///< `nv_lock` works.
inline constexpr std::uint32_t platform_read = 1u << 16;
inline constexpr std::uint32_t owner_read = 1u << 17;
inline constexpr std::uint32_t auth_read = 1u << 18;
inline constexpr std::uint32_t no_lockout = 1u << 25;
inline constexpr std::uint32_t platform_create = 1u << 30;
} // namespace nv

namespace detail {

enum class command : std::uint32_t {
  evict_control = 0x120,
  hierarchy_control = 0x121,
  nv_undefine = 0x122,
  nv_define = 0x12A,
  create_primary = 0x131,
  nv_increment = 0x134,
  nv_write = 0x137,
  nv_write_lock = 0x138,
  pcr_reset = 0x13D,
  self_test = 0x143,
  startup = 0x144,
  shutdown = 0x145,
  nv_read = 0x14E,
  create = 0x153,
  load = 0x157,
  unseal = 0x15E,
  flush = 0x165,
  policy_auth_value = 0x16B,
  start_session = 0x176,
  get_capability = 0x17A,
  get_random = 0x17B,
  pcr_read = 0x17E,
  policy_pcr = 0x17F,
  pcr_extend = 0x182,
  policy_digest = 0x189,
};

inline constexpr std::uint16_t without_sessions = 0x8001, with_sessions = 0x8002;
inline constexpr std::uint16_t null_algorithm = 0x0010;

/** Writes a command. Running out of room shows at the end. */
class RELOCO_POINTER command_writer {
public:
  command_writer(reloco::span<std::byte> out RELOCO_LIFETIMEBOUND, std::uint16_t tag, command c) noexcept : out_(out) {
    u16(tag);
    u32(0); // the size
    u32(static_cast<std::uint32_t>(c));
  }
  command_writer &u8(std::uint8_t v) noexcept RELOCO_LIFETIMEBOUND {
    good_ = out_.try_write_u8(v).has_value() && good_;
    return *this;
  }
  command_writer &u16(std::uint16_t v) noexcept RELOCO_LIFETIMEBOUND {
    good_ = out_.try_write_be(v).has_value() && good_;
    return *this;
  }
  command_writer &u32(std::uint32_t v) noexcept RELOCO_LIFETIMEBOUND {
    good_ = out_.try_write_be(v).has_value() && good_;
    return *this;
  }
  command_writer &bytes(reloco::span<const std::byte> v) noexcept RELOCO_LIFETIMEBOUND {
    good_ = out_.try_write_bytes(v).has_value() && good_;
    return *this;
  }
  /** With the size in front, in 16 bits. */
  command_writer &sized(reloco::span<const std::byte> v) noexcept RELOCO_LIFETIMEBOUND {
    return u16(static_cast<std::uint16_t>(v.size())).bytes(v);
  }
  /** The authorization of a handle whose password is empty. */
  command_writer &no_password() noexcept RELOCO_LIFETIMEBOUND { return u32(9).u32(0x4000'0009).u16(0).u8(0).u16(0); }
  command_writer &pcrs(hash bank, pcr_set set) noexcept RELOCO_LIFETIMEBOUND {
    u32(1).u16(static_cast<std::uint16_t>(bank)).u8(3);
    return u8(static_cast<std::uint8_t>(set.bits & 0xFF))
        .u8(static_cast<std::uint8_t>((set.bits >> 8) & 0xFF))
        .u8(static_cast<std::uint8_t>((set.bits >> 16) & 0xFF));
  }
  /** The size of the command, which goes into its header. */
  [[nodiscard]] reloco::result<std::size_t> finish() noexcept {
    const std::size_t n = out_.position();
    if (!good_ || !out_.try_patch<reloco::byte_order::big>(2, static_cast<std::uint32_t>(n)))
      return reloco::unexpected(reloco::error::capacity_exceeded);
    return n;
  }

private:
  reloco::byte_writer out_;
  bool good_ = true;
};

/** Reads what has its size in front, in 16 bits. */
[[nodiscard]] inline reloco::result<reloco::span<const std::byte>> read_sized(reloco::byte_reader &in) noexcept {
  RELOCO_ASSIGN_OR_RETURN(const std::uint16_t n, in.try_read_be<std::uint16_t>());
  return in.try_read_bytes(n);
}

[[nodiscard]] constexpr reloco::error error_of(std::uint32_t code) noexcept {
  if ((code & 0x80) != 0) { // about a parameter, handle or session, whose number is in the other bits
    switch (code & 0x3F) {
    case 0x05: // HIERARCHY: turned off
    case 0x0E: // AUTH_FAIL
    case 0x1D: // POLICY_FAIL
    case 0x22: // BAD_AUTH
      return reloco::error::permission_denied;
    case 0x0B: // HANDLE
      return reloco::error::not_found;
    case 0x1F: // INTEGRITY
      return reloco::error::security_violation;
    case 0x01: // ASYMMETRIC
    case 0x03: // HASH
    case 0x26: // CURVE
      return reloco::error::unsupported_operation;
    default:
      return reloco::error::invalid_argument;
    }
  }
  switch (code) {
  case 0x100: // INITIALIZE
    return reloco::error::not_initialized;
  case 0x120: // DISABLED
  case 0x128: // PCR_CHANGED
  case 0x12F: // AUTH_UNAVAILABLE
  case 0x148: // NV_LOCKED
  case 0x149: // NV_AUTHORIZATION
  case 0x921: // LOCKOUT
    return reloco::error::permission_denied;
  case 0x143: // COMMAND_CODE
    return reloco::error::unsupported_operation;
  case 0x14A: // NV_UNINITIALIZED
    return reloco::error::not_found;
  case 0x14C: // NV_DEFINED
    return reloco::error::already_exists;
  case 0x14B: // NV_SPACE
  case 0x902: // OBJECT_MEMORY
  case 0x903: // SESSION_MEMORY
  case 0x905: // SESSION_HANDLES
  case 0x906: // OBJECT_HANDLES
    return reloco::error::no_space;
  default: // REFERENCE_H0 and the next: a handle that is not in use
    return (code & ~0xFu) == 0x910 ? reloco::error::not_found : reloco::error::io_error;
  }
}

} // namespace detail

/** @brief The banks that measure: bit `bank_bit(h)` of `active_banks()`. */
[[nodiscard]] constexpr std::uint32_t bank_bit(hash h) noexcept { return 1u << (static_cast<unsigned>(h) & 0x1F); }

/**
 * @brief A TPM 2.0. Use it from one thread; nothing else may talk to the TPM meanwhile.
 * @tparam Transport `tis`, `crb`, or anything with their `transmit`.
 */
template <typename Transport> class RELOCO_POINTER tpm2 {
public:
  /** @param buffer For commands and what comes back; 1 KiB is enough for all here. */
  tpm2(const Transport &transport RELOCO_LIFETIMEBOUND, reloco::span<std::byte> buffer RELOCO_LIFETIMEBOUND) noexcept
      : transport_(transport), buffer_(buffer) {}
  tpm2(const tpm2 &) = delete;
  tpm2 &operator=(const tpm2 &) = delete;

  /** @brief What the TPM answered last: 0, or a `TPM_RC`. */
  [[nodiscard]] std::uint32_t last_code() const noexcept { return code_; }

  /** @brief After a reset, by the first program that uses the TPM. Fine if it was done already. */
  [[nodiscard]] reloco::result<void> startup(bool resume = false) noexcept {
    const auto r = simple(command::startup, resume ? 1 : 0);
    if (!r && code_ == 0x100) // INITIALIZE: not expected any more
      return {};
    return r;
  }
  /** @brief Before the power goes. With @p for_resume, `startup(true)` finds the PCRs as they are now. */
  [[nodiscard]] reloco::result<void> shutdown(bool for_resume = false) noexcept {
    return simple(command::shutdown, for_resume ? 1 : 0);
  }
  /** @brief Tests what was not tested yet, or everything again. */
  [[nodiscard]] reloco::result<void> self_test(bool all = false) noexcept {
    writer w = open(command::self_test);
    w.u8(all ? 1 : 0);
    return done(run(w));
  }

  /** @brief Fills @p out with random numbers. */
  [[nodiscard]] reloco::result<void> random(reloco::span<std::byte> out) noexcept {
    while (!out.empty()) {
      writer w = open(command::get_random);
      w.u16(static_cast<std::uint16_t>(out.size() < 32 ? out.size() : 32));
      RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader in, run(w));
      RELOCO_ASSIGN_OR_RETURN(const auto got, detail::read_sized(in));
      if (got.empty() || got.size() > out.size())
        return reloco::unexpected(reloco::error::io_error);
      out.first(got.size()).copy_from(got);
      out = out.subspan(got.size());
    }
    return {};
  }

  /** @brief A `TPM_PT` property, such as 0x105, the manufacturer as four letters. */
  [[nodiscard]] reloco::result<std::uint32_t> property(std::uint32_t which) noexcept {
    writer w = open(command::get_capability);
    w.u32(6).u32(which).u32(1);
    RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader in, run(w));
    RELOCO_RETURN_IF_ERROR(in.try_skip(5)); // whether there is more, and that these are properties
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t count, in.try_read_be<std::uint32_t>());
    if (count == 0)
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t found, in.try_read_be<std::uint32_t>());
    if (found != which)
      return reloco::unexpected(reloco::error::not_found);
    return in.try_read_be<std::uint32_t>();
  }

  // ---- PCRs ----

  /** @brief Which banks are in use, as `bank_bit`s: each measurement has to go into all of them. */
  [[nodiscard]] reloco::result<std::uint32_t> active_banks() noexcept {
    writer w = open(command::get_capability);
    w.u32(5).u32(0).u32(1);
    RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader in, run(w));
    RELOCO_RETURN_IF_ERROR(in.try_skip(5));
    RELOCO_ASSIGN_OR_RETURN(std::uint32_t count, in.try_read_be<std::uint32_t>());
    std::uint32_t banks = 0;
    for (; count != 0; --count) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint16_t h, in.try_read_be<std::uint16_t>());
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t size, in.try_read_u8());
      RELOCO_ASSIGN_OR_RETURN(const auto selected, in.try_read_bytes(size));
      bool any = false;
      for (const std::byte b : selected)
        any = any || b != std::byte{0};
      if (any)
        banks |= bank_bit(static_cast<hash>(h));
    }
    return banks;
  }

  /** @brief PCR := hash(PCR, @p digest), in one bank. */
  [[nodiscard]] reloco::result<void> extend(unsigned pcr, hash bank, reloco::span<const std::byte> digest) noexcept {
    if (digest.size() != digest_size(bank))
      return reloco::unexpected(reloco::error::invalid_argument);
    writer w = open(command::pcr_extend, detail::with_sessions);
    w.u32(pcr).no_password().u32(1).u16(static_cast<std::uint16_t>(bank)).bytes(digest);
    return done(run(w));
  }
  /** @brief Reads one PCR into @p out, which has the size of a digest. `not_found` if the bank is not in use. */
  [[nodiscard]] reloco::result<void> read_pcr(unsigned pcr, hash bank, reloco::span<std::byte> out) noexcept {
    if (pcr > 23 || out.size() != digest_size(bank))
      return reloco::unexpected(reloco::error::invalid_argument);
    writer w = open(command::pcr_read);
    w.pcrs(bank, {1u << pcr});
    RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader in, run(w));
    RELOCO_RETURN_IF_ERROR(in.try_skip(4 + 4 + 2 + 1 + 3)); // a counter of changes, and the selection
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t count, in.try_read_be<std::uint32_t>());
    if (count != 1)
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_ASSIGN_OR_RETURN(const auto value, detail::read_sized(in));
    if (value.size() != out.size())
      return reloco::unexpected(reloco::error::io_error);
    out.copy_from(value);
    return {};
  }
  /** @brief Back to zeros. Allowed for PCR 16 and 23 only, as a rule. */
  [[nodiscard]] reloco::result<void> reset_pcr(unsigned pcr) noexcept {
    writer w = open(command::pcr_reset, detail::with_sessions);
    w.u32(pcr).no_password();
    return done(run(w));
  }

  // ---- Objects ----

  /**
   * @brief Makes the storage root key of @p hierarchy: the same P-256 key each time, until the hierarchy is cleared.
   * `flush` it afterwards.
   */
  [[nodiscard]] RELOCO_NOINLINE reloco::result<handle> create_storage_key(handle hierarchy = owner) noexcept {
    writer w = open(command::create_primary, detail::with_sessions);
    w.u32(hierarchy).no_password();
    w.u16(4).u16(0).u16(0); // no password, no data
    // The template that the TCG gives for this key: P-256, AES-128 in CFB mode for what is below it.
    w.u16(90).u16(0x0023).u16(static_cast<std::uint16_t>(hash::sha256)).u32(0x0003'0472).u16(0);
    w.u16(0x0006).u16(128).u16(0x0043).u16(detail::null_algorithm).u16(0x0003).u16(detail::null_algorithm);
    const reloco::array<std::byte, 32> zeros{};
    w.sized(zeros).sized(zeros);
    w.u16(0).u32(0); // nothing about how it was made
    RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader in, run(w));
    return in.try_read_be<handle>();
  }
  /** @brief Keeps a copy of @p object at @p at, such as `storage_root_key`, over resets. */
  [[nodiscard]] reloco::result<void> make_persistent(handle object, handle at) noexcept {
    writer w = open(command::evict_control, detail::with_sessions);
    w.u32(owner).u32(object).no_password().u32(at);
    return done(run(w));
  }
  /** @brief Removes a persistent object. */
  [[nodiscard]] reloco::result<void> remove_persistent(handle at) noexcept { return make_persistent(at, at); }
  /** @brief Removes an object or session from the TPM's memory, which has room for three or so. */
  [[nodiscard]] reloco::result<void> flush(handle h) noexcept {
    writer w = open(command::flush);
    w.u32(h);
    return done(run(w));
  }

  /** @brief Flushes @p h after something else, whose `last_code()` stays. */
  void release(handle h) noexcept {
    const std::uint32_t code = code_;
    (void)flush(h);
    code_ = code;
  }

  // ---- NV memory ----

  /**
   * @brief Makes the index @p index (0x01xx'xxxx) of @p size bytes, 8 for a counter. @p authority is `owner`, or
   * `platform` together with `nv::platform_create`.
   */
  [[nodiscard]] reloco::result<void> nv_define(handle authority, std::uint32_t index, std::uint32_t attributes,
                                               std::uint16_t size) noexcept {
    writer w = open(command::nv_define, detail::with_sessions);
    w.u32(authority).no_password().u16(0);
    w.u16(14).u32(index).u16(static_cast<std::uint16_t>(hash::sha256)).u32(attributes).u16(0).u16(size);
    return done(run(w));
  }
  [[nodiscard]] reloco::result<void> nv_undefine(handle authority, std::uint32_t index) noexcept {
    writer w = open(command::nv_undefine, detail::with_sessions);
    w.u32(authority).u32(index).no_password();
    return done(run(w));
  }
  /** @param authority `owner`, `platform`, or @p index itself with `nv::auth_write`. */
  [[nodiscard]] reloco::result<void> nv_write(handle authority, std::uint32_t index, reloco::span<const std::byte> data,
                                              std::uint16_t offset = 0) noexcept {
    while (!data.empty()) {
      const std::size_t n = data.size() < 512 ? data.size() : 512;
      writer w = open(command::nv_write, detail::with_sessions);
      w.u32(authority).u32(index).no_password().sized(data.first(n)).u16(offset);
      RELOCO_RETURN_IF_ERROR(done(run(w)));
      data = data.subspan(n);
      offset = static_cast<std::uint16_t>(offset + n);
    }
    return {};
  }
  /** @brief Fills @p out. @param authority as for `nv_write`. */
  [[nodiscard]] reloco::result<void> nv_read(handle authority, std::uint32_t index, reloco::span<std::byte> out,
                                             std::uint16_t offset = 0) noexcept {
    while (!out.empty()) {
      const std::size_t n = out.size() < 512 ? out.size() : 512;
      writer w = open(command::nv_read, detail::with_sessions);
      w.u32(authority).u32(index).no_password().u16(static_cast<std::uint16_t>(n)).u16(offset);
      RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader in, run(w));
      RELOCO_RETURN_IF_ERROR(in.try_skip(4));
      RELOCO_ASSIGN_OR_RETURN(const auto got, detail::read_sized(in));
      if (got.size() != n)
        return reloco::unexpected(reloco::error::io_error);
      out.first(n).copy_from(got);
      out = out.subspan(n);
      offset = static_cast<std::uint16_t>(offset + n);
    }
    return {};
  }
  [[nodiscard]] reloco::result<void> nv_increment(handle authority, std::uint32_t index) noexcept {
    writer w = open(command::nv_increment, detail::with_sessions);
    w.u32(authority).u32(index).no_password();
    return done(run(w));
  }
  /** @brief No more writes until the next reset. */
  [[nodiscard]] reloco::result<void> nv_lock(handle authority, std::uint32_t index) noexcept {
    writer w = open(command::nv_write_lock, detail::with_sessions);
    w.u32(authority).u32(index).no_password();
    return done(run(w));
  }
  /** @brief Closes the platform hierarchy until the next reset: do this before you start a program you do not trust. */
  [[nodiscard]] reloco::result<void> disable_platform() noexcept {
    writer w = open(command::hierarchy_control, detail::with_sessions);
    w.u32(platform).no_password().u32(platform).u8(0);
    return done(run(w));
  }

  // ---- Policies ----

  /** @brief A policy session. With @p trial it only computes what the policy would be. */
  struct session {
    handle id = 0;
    reloco::array<std::byte, 32> nonce{}; ///< The TPM's.
  };
  [[nodiscard]] reloco::result<session> start_policy(bool trial) noexcept {
    writer w = open(command::start_session);
    const reloco::array<std::byte, 32> nonce{}; // the TPM's will be as long
    w.u32(null_hierarchy).u32(null_hierarchy).sized(nonce).u16(0).u8(trial ? 3 : 1).u16(detail::null_algorithm);
    w.u16(static_cast<std::uint16_t>(hash::sha256));
    RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader in, run(w));
    session s;
    RELOCO_ASSIGN_OR_RETURN(s.id, in.try_read_be<handle>());
    RELOCO_ASSIGN_OR_RETURN(const auto theirs, detail::read_sized(in));
    if (theirs.size() != s.nonce.size())
      return reloco::unexpected(reloco::error::io_error);
    s.nonce.as_span().copy_from(theirs);
    return s;
  }
  /**
   * @brief The PCRs must have certain values. @p expected is the SHA-256 of all of them, one after the other; empty:
   * those they have now.
   */
  [[nodiscard]] reloco::result<void> policy_pcrs(handle policy, hash bank, pcr_set pcrs,
                                                 reloco::span<const std::byte> expected = {}) noexcept {
    writer w = open(command::policy_pcr);
    w.u32(policy).sized(expected).pcrs(bank, pcrs);
    return done(run(w));
  }
  /** @brief The object's password must be proven. */
  [[nodiscard]] reloco::result<void> policy_password(handle policy) noexcept {
    writer w = open(command::policy_auth_value);
    w.u32(policy);
    return done(run(w));
  }
  [[nodiscard]] reloco::result<reloco::array<std::byte, 32>> policy_digest(handle policy) noexcept {
    writer w = open(command::policy_digest);
    w.u32(policy);
    RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader in, run(w));
    RELOCO_ASSIGN_OR_RETURN(const auto got, detail::read_sized(in));
    reloco::array<std::byte, 32> out{};
    if (got.size() != out.size())
      return reloco::unexpected(reloco::error::io_error);
    out.as_span().copy_from(got);
    return out;
  }

  // ---- For other commands ----

  using command = detail::command;
  using writer = detail::command_writer;

  /** @brief Begins a command, in the buffer. */
  [[nodiscard]] writer open(command c, std::uint16_t tag = detail::without_sessions) noexcept RELOCO_LIFETIMEBOUND {
    return writer(buffer_, tag, c);
  }
  /**
   * @brief Sends what is in the buffer; returns what comes after the header. A TPM that is not ready is asked again.
   */
  [[nodiscard]] RELOCO_NOINLINE reloco::result<reloco::byte_reader> run(writer &w) noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_ASSIGN_OR_RETURN(const std::size_t size, w.finish());
    return send(size);
  }
  /** @brief The buffer, to wipe secrets from it. */
  [[nodiscard]] reloco::span<std::byte> buffer() noexcept RELOCO_LIFETIMEBOUND { return buffer_; }

private:
  [[nodiscard]] reloco::result<reloco::byte_reader> send(std::size_t size) noexcept RELOCO_LIFETIMEBOUND {
    // An answer that says "again" is only a header, so that is all of the command that it overwrites.
    reloco::array<std::byte, 10> header{};
    header.as_span().copy_from(buffer_.first(10));
    for (int tries = 0;; ++tries) {
      RELOCO_ASSIGN_OR_RETURN(const std::size_t got, transport_.transmit(buffer_, size));
      if (got < 10 || got > buffer_.size())
        return reloco::unexpected(reloco::error::io_error);
      code_ = 0;
      for (std::size_t i = 6; i < 10; ++i)
        code_ = (code_ << 8) | std::to_integer<std::uint32_t>(buffer_[i]);
      if (code_ == 0)
        return reloco::byte_reader(buffer_.subspan(10, got - 10));
      const bool again = code_ == 0x922 || code_ == 0x908 || code_ == 0x90A; // RETRY, YIELDED, TESTING
      if (!again || got != 10 || tries == 1'000)
        return reloco::unexpected(detail::error_of(code_));
      buffer_.first(10).copy_from(header);
    }
  }
  [[nodiscard]] static reloco::result<void> done(const reloco::result<reloco::byte_reader> &r) noexcept {
    if (!r)
      return reloco::unexpected(r.error());
    return {};
  }
  [[nodiscard]] reloco::result<void> simple(command c, std::uint16_t v) noexcept {
    writer w = open(c);
    w.u16(v);
    return done(run(w));
  }

  const Transport &transport_;
  reloco::span<std::byte> buffer_;
  std::uint32_t code_ = 0;
};

} // namespace structo::tpm
