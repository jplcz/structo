// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file rpmb_file_cipher.hpp
 * @brief `structo::fs::rpmb_aead_cipher`: the cipher of `rpmb_files` (`fs/rpmb_files.hpp`), from a cipher of reloco.
 *
 * @code
 * structo::fs::rpmb_aead_cipher<reloco::aes_256_gcm> cipher(secret); // or reloco::chacha20_poly1305
 * @endcode
 *
 * The secret is one of the device that nobody else can read, such as from fuses or a key unit, and not the key of the
 * RPMB. Each volume gets a key of its own from it, by HKDF with the random `id` of the volume.
 *
 * The RPMB itself proves that nothing was changed, so the tags of the cipher are not kept.
 *
 * @warning Use a crypto library (a `RELOCO_CRYPTO_*` macro, see `reloco/digest.hpp`). Without one, reloco's own code
 * does this, which is not meant for security.
 */

#include <reloco/aead.hpp>
#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/hkdf.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/secure_wipe.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>

namespace structo::fs {

/** @brief See the top of this file. @p Aead must encrypt with a stream of bytes, as all AEAD ciphers of reloco do. */
template <typename Aead> class RELOCO_POINTER rpmb_aead_cipher {
public:
  explicit rpmb_aead_cipher(reloco::span<const std::byte> secret RELOCO_LIFETIMEBOUND) noexcept : secret_(secret) {}

  /** @brief Makes the key of the volume @p id. */
  [[nodiscard]] reloco::result<void> begin(reloco::span<const std::byte> id) noexcept {
    typename Aead::key_type key{};
    const auto made = reloco::hkdf_sha256(id, secret_, reloco::string_view("structo rpmb_files v1").as_bytes(), key);
    if (made)
      aead_.emplace(key);
    reloco::secure_wipe(key.as_span());
    return made;
  }
  /** @brief Encrypts or decrypts @p data. */
  [[nodiscard]] reloco::result<void> crypt(const reloco::array<std::byte, 12> &nonce,
                                           reloco::span<std::byte> data) noexcept {
    if (!aead_)
      return reloco::unexpected(reloco::error::invalid_state);
    // Both are an exclusive or with the same stream. The tag says nothing then, and is not used.
    const auto tag = aead_->seal(nonce, data);
    return tag ? reloco::result<void>() : reloco::unexpected(tag.error());
  }

private:
  reloco::span<const std::byte> secret_;
  reloco::optional<Aead> aead_{};
};

} // namespace structo::fs
