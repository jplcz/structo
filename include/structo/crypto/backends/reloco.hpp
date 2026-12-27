// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file backends/reloco.hpp
 * @brief Backend for `hash_ref` and `signature_verifier_ref` over reloco's `digest.hpp` and `signature.hpp`, which use
 * the crypto library that the program chooses with a `RELOCO_CRYPTO_*` macro: OpenSSL, Mbed TLS, Botan, wolfSSL,
 * libgcrypt, and others, or an engine of its own (see `reloco/digest.hpp`).
 *
 * @warning Without such a macro, reloco's own code computes the hashes. It is NOT meant for security: nobody reviewed
 * it, and it is not hardened. Whatever needs to be secure, such as a check of firmware, must choose a proper crypto
 * library instead of that fallback. There is no fallback for signatures: `is_supported` is `false` without a library.
 *
 * - Hashes: SHA-256, and SHA-1, which is broken, for protocols that ask for it.
 * - Signatures: `ecdsa_der` with SHA-256 and a key on P-256.
 * - Everything else is `error::unsupported_operation`. No heap, except for what the chosen library takes.
 *
 * @code
 * #include <structo/crypto/backends/reloco.hpp>
 *
 * reloco::array<structo::crypto::reloco_hash_slot, 2> slots; // one for each hash that is computed at the same time
 * structo::crypto::reloco_hash_context lib(slots.as_span()); // both outlive every ref and operation
 * structo::crypto::hash_ref hash(structo::crypto::reloco_hash_tag{}, lib);
 * structo::crypto::signature_verifier_ref verifier(structo::crypto::reloco_verifier_tag{});
 * auto ok = structo::crypto::try_verify_image(hash, verifier, structo::crypto::signature_scheme::ecdsa_der,
 *                                             structo::crypto::hash_algorithm::sha256, public_key_der, image, sig);
 * @endcode
 */

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <type_traits>

#include <reloco/array.hpp>
#include <reloco/der.hpp>
#include <reloco/digest.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/signature.hpp>
#include <reloco/span.hpp>
#include <reloco/value_ptr.hpp>
#include <reloco/value_ref.hpp>
#include <reloco/x509.hpp>
#include <structo/crypto/crypto_types.hpp>
#include <structo/crypto/hash_ref.hpp>
#include <structo/crypto/signature_verifier_ref.hpp>

namespace structo::crypto {

class reloco_hash_state;

/** @brief Room for one hash in progress. The libraries' states cannot move, and a `hash_operation` can. */
class reloco_hash_slot {
public:
  reloco_hash_slot() noexcept = default;
  reloco_hash_slot(const reloco_hash_slot &) = delete;
  reloco_hash_slot &operator=(const reloco_hash_slot &) = delete;

private:
  friend class reloco_hash_state;
  RELOCO_UNSAFE("an atomic, which changes only through its own operations")
  mutable std::atomic<bool> taken_{false};
  RELOCO_UNSAFE("only the one state that has set taken_ uses it, until it clears that")
  mutable reloco::optional<reloco::sha1_hasher> sha1_{};
  RELOCO_UNSAFE("as sha1_")
  mutable reloco::optional<reloco::sha256_hasher> sha256_{};
};

/** @brief The slots that hashes are computed in, by any number of threads. */
class RELOCO_POINTER reloco_hash_context {
public:
  explicit reloco_hash_context(reloco::span<const reloco_hash_slot> slots RELOCO_LIFETIMEBOUND) noexcept
      : slots_(slots) {}
  [[nodiscard]] reloco::span<const reloco_hash_slot> slots() const noexcept { return slots_; }

private:
  reloco::span<const reloco_hash_slot> slots_;
};

/** @brief Owns a slot that computes a hash, and gives it back when it dies. */
class RELOCO_POINTER reloco_hash_state {
public:
  /** @brief `busy` if all slots are taken. */
  [[nodiscard]] static reloco::result<reloco_hash_state> start(const reloco_hash_context &ctx RELOCO_LIFETIMEBOUND,
                                                               hash_algorithm alg) noexcept {
    for (const reloco_hash_slot &slot : ctx.slots()) {
      if (!slot.taken_.exchange(true, std::memory_order_acquire)) {
        if (alg == hash_algorithm::sha1) {
          slot.sha1_.emplace();
        } else {
          slot.sha256_.emplace();
        }
        return reloco_hash_state(slot);
      }
    }
    return reloco::unexpected(reloco::error::busy);
  }
  reloco_hash_state(reloco_hash_state &&other) noexcept : slot_(other.slot_) { other.slot_ = {}; }
  reloco_hash_state(const reloco_hash_state &) = delete;
  reloco_hash_state &operator=(const reloco_hash_state &) = delete;
  ~reloco_hash_state() {
    if (slot_) {
      RELOCO_UNSAFE("the slot is one of the context's, which outlives this, and ours until taken_ is cleared") {
        slot_->sha1_.reset();
        slot_->sha256_.reset();
        slot_->taken_.store(false, std::memory_order_release);
      }
    }
  }

  void update(reloco::span<const std::byte> data) noexcept {
    RELOCO_UNSAFE("an operation only uses a state that has its slot, which outlives it and is ours alone") {
      if (slot_->sha1_.has_value()) {
        slot_->sha1_->update(data);
      } else {
        slot_->sha256_->update(data);
      }
    }
  }
  [[nodiscard]] reloco::result<std::size_t> finish(reloco::span<std::byte> out) noexcept {
    RELOCO_UNSAFE("as in update") {
      return slot_->sha1_.has_value() ? write(slot_->sha1_->finish(), out) : write(slot_->sha256_->finish(), out);
    }
  }

private:
  explicit reloco_hash_state(const reloco_hash_slot &slot RELOCO_LIFETIMEBOUND) noexcept
      : slot_(std::addressof(slot)) {}
  template <typename Digest>
  [[nodiscard]] static reloco::result<std::size_t> write(const reloco::result<Digest> &digest,
                                                         reloco::span<std::byte> out) noexcept {
    if (!digest) {
      return reloco::unexpected(digest.error());
    }
    out.first(digest->size()).copy_from(digest->as_span());
    return digest->size();
  }

  reloco::value_ptr<const reloco_hash_slot> slot_;
};

struct reloco_hash_tag {};
struct reloco_verifier_tag {};

template <> struct hash_traits<reloco_hash_tag> {
  using context_type = reloco_hash_context;
  using state_type = reloco_hash_state;

  static reloco::result<state_type> try_start(reloco::value_ref<context_type> ctx, hash_algorithm alg) noexcept {
    return state_type::start(*ctx, alg);
  }
  static reloco::result<void> try_update(state_type &state, reloco::span<const std::byte> data) noexcept {
    state.update(data); // an error shows at the end
    return {};
  }
  static reloco::result<std::size_t> try_finish(state_type &state, reloco::span<std::byte> out) noexcept {
    return state.finish(out);
  }
  static bool is_supported(reloco::value_ref<context_type> /*ctx*/, hash_algorithm alg) noexcept {
    return alg == hash_algorithm::sha1 || alg == hash_algorithm::sha256;
  }
};

template <> struct signature_verifier_traits<reloco_verifier_tag> {
  using context_type = void;

  static reloco::result<void> try_verify(signature_scheme scheme, hash_algorithm alg,
                                         reloco::span<const std::byte> public_key, reloco::span<const std::byte> digest,
                                         reloco::span<const std::byte> signature) noexcept {
    if (digest.size() != digest_size(alg)) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    if (!is_supported(scheme) || alg != hash_algorithm::sha256) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    return verify_p256(public_key, digest, signature);
  }
  static constexpr bool is_supported(signature_scheme scheme) noexcept {
    return scheme == signature_scheme::ecdsa_der && reloco::can_verify_ecdsa_p256;
  }

private:
  // A template, so that nothing asks for a verifier that the library does not have.
  template <bool Available = reloco::can_verify_ecdsa_p256>
  static reloco::result<void> verify_p256(reloco::span<const std::byte> public_key,
                                          reloco::span<const std::byte> digest,
                                          reloco::span<const std::byte> signature) noexcept {
    if constexpr (Available) {
      using verifier = std::conditional_t<Available, reloco::ecdsa_p256_verifier, void>;
      const auto info = reloco::x509_public_key::parse(public_key);
      if (!info) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
      const auto key = info->p256();
      const auto raw = reloco::der::read_ecdsa_p256(signature);
      if (!key || !raw) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
      reloco::sha256_digest hash{};
      hash.as_span().copy_from(digest);
      verifier v(*key);
      return v.verify_digest(hash, *raw);
    } else {
      (void)public_key;
      (void)digest;
      (void)signature;
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
  }
};

} // namespace structo::crypto
