// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file seal.hpp
 * @brief Keeps a secret, such as the key of a disk, that only this TPM gives back, and only while the system that was
 * started is the one it was sealed for: `structo::tpm::seal` and `unseal`.
 *
 * @code
 * structo::tpm::seal_options with;
 * with.pcrs = structo::tpm::pcr_set::of({0, 4, 7, 8});
 * with.pin = pin.as_bytes();                                         // optional: up to 32 bytes
 * reloco::array<std::byte, structo::tpm::max_sealed_size> file;
 * RELOCO_ASSIGN_OR_RETURN(const auto sealed, structo::tpm::seal(tpm, disk_key, with, file)); // store it anywhere
 *
 * // At the next start:
 * RELOCO_ASSIGN_OR_RETURN(const std::size_t n, structo::tpm::unseal(tpm, sealed, pin.as_bytes(), key));
 * RELOCO_RETURN_IF_ERROR(tpm.extend(8, structo::tpm::hash::sha256, *reloco::sha256("done"))); // nobody else gets it
 * @endcode
 *
 * To seal for a system that runs after an update, give the PCR values it will have, as `event_log.hpp` computes them:
 * `expected_pcrs` is their SHA-256, one after the other in the order of their numbers.
 *
 * What is not protected:
 * - The secret itself crosses the wires between the CPU and the TPM as it is. Somebody who opens the machine can read
 *   it there, unless the TPM is in the CPU or its firmware. With a PIN they need that as well: it crosses only when
 *   sealing, and the TPM locks itself after some wrong ones.
 * - Whoever can reset only the TPM, with a wire, can measure the right values again.
 *
 * @warning Without a `RELOCO_CRYPTO_*` macro, reloco's own code does the HMAC of the PIN. It is NOT meant for security:
 * nobody reviewed it, and it is not hardened. Whatever needs to be secure must choose a proper crypto library instead
 * of that fallback (see reloco's `digest.hpp`).
 */

#include <reloco/array.hpp>
#include <reloco/byte_cursor.hpp>
#include <reloco/constant_time.hpp>
#include <reloco/digest.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/secure_wipe.hpp>
#include <reloco/span.hpp>
#include <structo/tpm/tpm2.hpp>

#include <cstddef>
#include <cstdint>
#include <initializer_list>

namespace structo::tpm {

/** @brief The longest secret. */
inline constexpr std::size_t max_secret_size = 128;
/** @brief Room for what `seal` writes. */
inline constexpr std::size_t max_sealed_size = 512;

struct RELOCO_POINTER seal_options {
  pcr_set pcrs{};
  hash bank = hash::sha256;
  reloco::span<const std::byte> expected_pcrs{}; ///< 32 bytes, or empty for the values of now.
  reloco::span<const std::byte> pin{};           ///< Not longer than 32 bytes, and without a zero at the end.
  /** @brief The key below which the secret is; 0: the storage root key of the owner, made for the moment. */
  handle parent = 0;
};

namespace detail {

[[nodiscard]] inline bool good_pin(reloco::span<const std::byte> pin) noexcept {
  return pin.size() <= 32 && (pin.empty() || pin[pin.size() - 1] != std::byte{0});
}

/** HMAC(pin, SHA-256(hashed) | nonces | attributes): what proves the PIN to the TPM, and its answer to us. */
[[nodiscard]] RELOCO_NOINLINE inline reloco::result<reloco::sha256_digest>
prove(reloco::span<const std::byte> pin, const reloco::sha256_digest &hashed, reloco::span<const std::byte> newer,
      reloco::span<const std::byte> older, std::uint8_t attributes) noexcept {
  const reloco::array<std::byte, 1> last{std::byte{attributes}};
  reloco::hmac_sha256_hasher h(pin);
  return h.update(hashed.as_span()).update(newer).update(older).update(last.as_span()).finish();
}

/** What the TPM hashes of a command or an answer: some numbers, and the rest. */
[[nodiscard]] RELOCO_NOINLINE inline reloco::result<reloco::sha256_digest>
hash_of(std::initializer_list<std::uint32_t> numbers, reloco::span<const std::byte> rest) noexcept {
  reloco::sha256_hasher h;
  for (const std::uint32_t n : numbers) {
    const reloco::array<std::byte, 4> be{static_cast<std::byte>(n >> 24), static_cast<std::byte>((n >> 16) & 0xFF),
                                         static_cast<std::byte>((n >> 8) & 0xFF), static_cast<std::byte>(n & 0xFF)};
    h.update(be.as_span());
  }
  return h.update(rest).finish();
}

/** What `seal` wrote: a mark, the bank, the PCRs, whether there is a PIN, and the TPM's two parts. */
struct RELOCO_POINTER sealed_parts {
  static constexpr std::uint32_t mark = 0x5450'4D31; // "TPM1"
  hash bank = hash::sha256;
  pcr_set pcrs{};
  bool pin = false;
  reloco::span<const std::byte> secret_part{};
  reloco::span<const std::byte> public_part{};

  [[nodiscard]] static reloco::result<sealed_parts>
  parse(reloco::span<const std::byte> in RELOCO_LIFETIMEBOUND) noexcept {
    reloco::byte_reader r(in);
    sealed_parts p;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t m, r.try_read_be<std::uint32_t>());
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t bank, r.try_read_be<std::uint16_t>());
    RELOCO_ASSIGN_OR_RETURN(p.pcrs.bits, r.try_read_be<std::uint32_t>());
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t pin, r.try_read_u8());
    RELOCO_ASSIGN_OR_RETURN(p.secret_part, read_sized(r));
    RELOCO_ASSIGN_OR_RETURN(p.public_part, read_sized(r));
    if (m != mark || pin > 1)
      return reloco::unexpected(reloco::error::invalid_argument);
    p.bank = static_cast<hash>(bank);
    p.pin = pin != 0;
    return p;
  }
};

/** What a session has to go through for the policy. */
template <typename Tpm>
[[nodiscard]] RELOCO_NOINLINE reloco::result<void> fulfil(Tpm &tpm, handle session, hash bank, pcr_set pcrs,
                                                          reloco::span<const std::byte> expected, bool pin) noexcept {
  if (pcrs.bits != 0)
    RELOCO_RETURN_IF_ERROR(tpm.policy_pcrs(session, bank, pcrs, expected));
  return pin ? tpm.policy_password(session) : reloco::result<void>{};
}

/** The digest of the policy, by a session that only computes it. */
template <typename Tpm>
[[nodiscard]] RELOCO_NOINLINE reloco::result<reloco::array<std::byte, 32>>
policy_of(Tpm &tpm, const seal_options &with) noexcept {
  RELOCO_ASSIGN_OR_RETURN(const auto trial, tpm.start_policy(true));
  const auto done = fulfil(tpm, trial.id, with.bank, with.pcrs, with.expected_pcrs, !with.pin.empty());
  auto digest = done ? tpm.policy_digest(trial.id) : reloco::unexpected(done.error());
  tpm.release(trial.id);
  return digest;
}

template <typename Tpm>
[[nodiscard]] RELOCO_NOINLINE reloco::result<reloco::span<const std::byte>>
create_sealed(Tpm &tpm, handle parent, reloco::span<const std::byte> secret, const seal_options &with,
              const reloco::array<std::byte, 32> &policy, reloco::span<std::byte> out RELOCO_LIFETIMEBOUND) noexcept {
  auto w = tpm.open(command::create, with_sessions);
  w.u32(parent).no_password();
  w.u16(static_cast<std::uint16_t>(4 + with.pin.size() + secret.size())).sized(with.pin).sized(secret);
  // Sealed data that stays below this parent and this TPM, and that nothing but the policy opens. Without a PIN there
  // is nothing to guess, so that other users' wrong passwords do not lock it.
  const std::uint32_t attributes = 0x12u | (with.pin.empty() ? 1u << 10 : 0);
  w.u16(2 + 2 + 4 + 2 + 32 + 2 + 2).u16(0x0008).u16(static_cast<std::uint16_t>(hash::sha256)).u32(attributes);
  w.sized(policy).u16(null_algorithm).u16(0);
  w.u16(0).u32(0); // nothing about how it was made
  RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader in, tpm.run(w));
  RELOCO_RETURN_IF_ERROR(in.try_skip(4));
  RELOCO_ASSIGN_OR_RETURN(const auto secret_part, read_sized(in));
  RELOCO_ASSIGN_OR_RETURN(const auto public_part, read_sized(in));

  if (out.size() < 15 + secret_part.size() + public_part.size())
    return reloco::unexpected(reloco::error::capacity_exceeded);
  reloco::byte_writer to(out);
  RELOCO_RETURN_IF_ERROR(to.try_write_be(sealed_parts::mark));
  RELOCO_RETURN_IF_ERROR(to.try_write_be(static_cast<std::uint16_t>(with.bank)));
  RELOCO_RETURN_IF_ERROR(to.try_write_be(with.pcrs.bits));
  RELOCO_RETURN_IF_ERROR(to.try_write_u8(with.pin.empty() ? 0 : 1));
  RELOCO_RETURN_IF_ERROR(to.try_write_be(static_cast<std::uint16_t>(secret_part.size())));
  RELOCO_RETURN_IF_ERROR(to.try_write_bytes(secret_part));
  RELOCO_RETURN_IF_ERROR(to.try_write_be(static_cast<std::uint16_t>(public_part.size())));
  RELOCO_RETURN_IF_ERROR(to.try_write_bytes(public_part));
  return reloco::span<const std::byte>(out.first(to.position()));
}

/** A sealed object in the TPM's memory. */
struct loaded_object {
  handle id = 0;
  reloco::array<std::byte, 34> name{};
};
template <typename Tpm>
[[nodiscard]] RELOCO_NOINLINE reloco::result<loaded_object> load_sealed(Tpm &tpm, handle parent,
                                                                        const sealed_parts &p) noexcept {
  auto w = tpm.open(command::load, with_sessions);
  w.u32(parent).no_password().sized(p.secret_part).sized(p.public_part);
  RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader in, tpm.run(w));
  loaded_object o;
  RELOCO_ASSIGN_OR_RETURN(o.id, in.try_read_be<handle>());
  RELOCO_RETURN_IF_ERROR(in.try_skip(4));
  RELOCO_ASSIGN_OR_RETURN(const auto name, read_sized(in));
  if (name.size() != o.name.size()) {
    tpm.release(o.id);
    return reloco::unexpected(reloco::error::io_error);
  }
  o.name.as_span().copy_from(name);
  return o;
}

/** Asks for the secret in a session that has fulfilled the policy. */
template <typename Tpm>
[[nodiscard]] RELOCO_NOINLINE reloco::result<std::size_t>
open_sealed(Tpm &tpm, const loaded_object &object, const typename Tpm::session &policy,
            reloco::span<const std::byte> pin, reloco::span<std::byte> out) noexcept {
  constexpr std::uint8_t keep_session = 1;
  constexpr auto code = static_cast<std::uint32_t>(command::unseal);
  reloco::array<std::byte, 16> nonce{};
  RELOCO_RETURN_IF_ERROR(tpm.random(nonce));
  auto w = tpm.open(command::unseal, with_sessions);
  w.u32(object.id);
  if (pin.empty()) {
    w.u32(4 + 2 + 16 + 1 + 2).u32(policy.id).sized(nonce).u8(keep_session).u16(0);
  } else {
    RELOCO_ASSIGN_OR_RETURN(const auto hashed, hash_of({code}, object.name));
    RELOCO_ASSIGN_OR_RETURN(const auto proof, prove(pin, hashed, nonce, policy.nonce, keep_session));
    w.u32(4 + 2 + 16 + 1 + 2 + 32).u32(policy.id).sized(nonce).u8(keep_session).sized(proof);
  }
  RELOCO_ASSIGN_OR_RETURN(reloco::byte_reader in, tpm.run(w));
  RELOCO_ASSIGN_OR_RETURN(const std::uint32_t size, in.try_read_be<std::uint32_t>());
  RELOCO_ASSIGN_OR_RETURN(const auto parameters, in.try_read_bytes(size));
  if (!pin.empty()) { // Only the TPM can have said that: nobody else knows the PIN.
    RELOCO_ASSIGN_OR_RETURN(const auto theirs, read_sized(in));
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t attributes, in.try_read_u8());
    RELOCO_ASSIGN_OR_RETURN(const auto proof, read_sized(in));
    RELOCO_ASSIGN_OR_RETURN(const auto hashed, hash_of({0, code}, parameters));
    RELOCO_ASSIGN_OR_RETURN(const auto right, prove(pin, hashed, theirs, nonce, attributes));
    if (!reloco::ct_eq(proof, right.as_span()).declassify())
      return reloco::unexpected(reloco::error::security_violation);
  }
  reloco::byte_reader data(parameters);
  RELOCO_ASSIGN_OR_RETURN(const auto secret, read_sized(data));
  if (secret.size() > out.size())
    return reloco::unexpected(reloco::error::capacity_exceeded);
  out.first(secret.size()).copy_from(secret);
  return secret.size();
}

} // namespace detail

/** @brief Seals @p secret into @p out, and returns the part of it that was written. Nothing in there is secret. */
template <typename Transport>
[[nodiscard]] reloco::result<reloco::span<const std::byte>>
seal(tpm2<Transport> &tpm, reloco::span<const std::byte> secret, const seal_options &with,
     reloco::span<std::byte> out RELOCO_LIFETIMEBOUND) noexcept {
  if (secret.empty() || secret.size() > max_secret_size || !detail::good_pin(with.pin) || (with.pcrs.bits >> 24) != 0 ||
      (with.pcrs.bits == 0 && with.pin.empty()) || (!with.expected_pcrs.empty() && with.expected_pcrs.size() != 32))
    return reloco::unexpected(reloco::error::invalid_argument);
  RELOCO_ASSIGN_OR_RETURN(const auto policy, detail::policy_of(tpm, with));
  handle parent = with.parent;
  if (parent == 0) {
    RELOCO_ASSIGN_OR_RETURN(parent, tpm.create_storage_key());
  }
  const auto r = detail::create_sealed(tpm, parent, secret, with, policy, out);
  reloco::secure_wipe(tpm.buffer());
  if (with.parent == 0)
    tpm.release(parent);
  return r;
}

/**
 * @brief Gets the secret back; returns its size. `permission_denied` if the PCRs or the PIN are others,
 * `security_violation` if @p sealed was changed or is of another TPM, `invalid_argument` if it is nothing of the kind.
 * @param parent As it was for `seal`.
 */
template <typename Transport>
[[nodiscard]] reloco::result<std::size_t> unseal(tpm2<Transport> &tpm, reloco::span<const std::byte> sealed,
                                                 reloco::span<const std::byte> pin, reloco::span<std::byte> out,
                                                 handle parent = 0) noexcept {
  RELOCO_ASSIGN_OR_RETURN(const auto parts, detail::sealed_parts::parse(sealed));
  if (!detail::good_pin(pin))
    return reloco::unexpected(reloco::error::invalid_argument);
  if (parts.pin == pin.empty())
    return reloco::unexpected(reloco::error::permission_denied);
  const bool own = parent == 0;
  if (own) {
    RELOCO_ASSIGN_OR_RETURN(parent, tpm.create_storage_key());
  }
  const auto object = detail::load_sealed(tpm, parent, parts);
  if (own)
    tpm.release(parent);
  if (!object)
    return reloco::unexpected(object.error());

  const auto policy = tpm.start_policy(false);
  if (!policy) {
    tpm.release(object->id);
    return reloco::unexpected(policy.error());
  }
  const auto done = detail::fulfil(tpm, policy->id, parts.bank, parts.pcrs, {}, parts.pin);
  const auto size = done ? detail::open_sealed(tpm, *object, *policy, pin, out) : reloco::unexpected(done.error());
  reloco::secure_wipe(tpm.buffer());
  tpm.release(policy->id);
  tpm.release(object->id);
  return size;
}

} // namespace structo::tpm
