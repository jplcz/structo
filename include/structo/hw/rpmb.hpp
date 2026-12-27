// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file rpmb.hpp
 * @brief `structo::hw::rpmb`: the replay-protected memory block of an eMMC or UFS device.
 *
 * A small area of the device that only who has its key can write, and whose answers nobody can forge or repeat. Good
 * for a rollback counter (`boot/rollback_counter.hpp`), a count of wrong PINs, and the like. Anybody can read it: what
 * is secret must be encrypted.
 *
 * @code
 * struct my_env {
 *   // HMAC-SHA256 with the RPMB key: by the crypto unit that has it, or rpmb_key, which keeps it in memory.
 *   reloco::result<reloco::sha256_digest> mac(reloco::span<const std::byte> message) const noexcept;
 *   reloco::result<void> random(reloco::span<std::byte> out) const noexcept; // that nobody can guess
 * };
 * struct my_transport { // one frame of 512 bytes, to or from the RPMB partition
 *   // eMMC: CMD23 for one block, with the reliable write bit if `reliable`, then CMD25. UFS: SECURITY PROTOCOL OUT.
 *   reloco::result<void> rpmb_send(reloco::span<const std::byte> frame, bool reliable) noexcept;
 *   // eMMC: CMD23 for one block, then CMD18. UFS: SECURITY PROTOCOL IN.
 *   reloco::result<void> rpmb_receive(reloco::span<std::byte> frame) noexcept;
 * };
 *
 * structo::hw::rpmb<my_transport, my_env> store(transport, env);
 * RELOCO_RETURN_IF_ERROR(store.write(3, block)); // 256 bytes, all or nothing
 * RELOCO_RETURN_IF_ERROR(store.read(3, block));
 * @endcode
 *
 * The key is programmed once in the life of the device, with `program_key()`, in the factory: whoever can watch the
 * bus then sees it. Derive it from a secret in the SoC, differently for each device.
 *
 * A write that fails with an error of the transport may have been done or not: read the block.
 *
 * @warning `rpmb_key` uses `reloco/digest.hpp`. Without a crypto library, that is reloco's own code, which is NOT meant
 * for security: choose a library as described there.
 *
 * NVMe has an RPMB as well, with another frame format, which this does not speak.
 */

#include <reloco/array.hpp>
#include <reloco/constant_time.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/digest.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/secret.hpp>
#include <reloco/secure_wipe.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <utility>

namespace structo::hw {

/** @brief The MAC of a `rpmb` `Env`, with a key in memory, which is cleared at the end. See the warning above. */
class rpmb_key {
public:
  using bytes = reloco::array<std::byte, 32>;

  explicit rpmb_key(reloco::secret<bytes> key) noexcept : key_(std::move(key)) {}

  [[nodiscard]] reloco::result<reloco::sha256_digest> mac(reloco::span<const std::byte> message) const noexcept {
    return reloco::hmac_sha256(key_.expose().as_span(), message);
  }

private:
  reloco::secret<bytes> key_;
};

template <typename Transport, typename Env> class RELOCO_POINTER rpmb {
public:
  static constexpr std::size_t block_size = 256;
  static constexpr std::size_t frame_size = 512;

  rpmb(Transport &transport RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND) noexcept
      : transport_(transport), env_(env) {}

  /**
   * @brief How many writes there were: this also tells whether the key is right (`security_violation` if not), and
   * whether there is one (`invalid_state` if not).
   */
  [[nodiscard]] reloco::result<std::uint32_t> write_counter() noexcept {
    clear();
    RELOCO_RETURN_IF_ERROR(ask(request::read_counter));
    return static_cast<std::uint32_t>(get(at_counter, 4));
  }

  /** @brief Reads block @p block, and makes sure that it is what the device has now. */
  [[nodiscard]] reloco::result<void> read(std::uint16_t block, reloco::span<std::byte> out) noexcept {
    if (out.size() != block_size)
      return reloco::unexpected(reloco::error::invalid_argument);
    clear();
    put(at_address, 2, block);
    RELOCO_RETURN_IF_ERROR(ask(request::read_data));
    if (get(at_address, 2) != block)
      return reloco::unexpected(reloco::error::security_violation);
    out.copy_from(part(at_data, block_size));
    return {};
  }

  /** @brief Writes block @p block. `no_space` if the device has counted 2^32 writes: it takes none any more. */
  [[nodiscard]] reloco::result<void> write(std::uint16_t block, reloco::span<const std::byte> data) noexcept {
    if (data.size() != block_size)
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t count, write_counter());
    clear();
    part(at_data, block_size).copy_from(data);
    put(at_counter, 4, count);
    put(at_address, 2, block);
    put(at_block_count, 2, 1);
    put(at_type, 2, static_cast<std::uint32_t>(request::write_data));
    RELOCO_RETURN_IF_ERROR(sign());
    RELOCO_RETURN_IF_ERROR(transport_.rpmb_send(frame_.as_span(), true));
    RELOCO_RETURN_IF_ERROR(read_result(request::write_data));
    RELOCO_RETURN_IF_ERROR(authenticate());
    // One more than before, or this is the answer to another write.
    if (get(at_address, 2) != block || get(at_counter, 4) != count + 1)
      return reloco::unexpected(reloco::error::security_violation);
    return {};
  }

  /** @brief Sets the key, which cannot be undone, and which the device allows once. */
  [[nodiscard]] reloco::result<void> program_key(reloco::span<const std::byte> key) noexcept {
    if (key.size() != 32)
      return reloco::unexpected(reloco::error::invalid_argument);
    clear();
    part(at_mac, key.size()).copy_from(key);
    put(at_type, 2, static_cast<std::uint32_t>(request::program_key));
    const auto sent = transport_.rpmb_send(frame_.as_span(), true);
    reloco::secure_wipe(frame_);
    if (!sent)
      return sent;
    return read_result(request::program_key);
  }

private:
  // A frame, highest byte first.
  static constexpr std::size_t at_mac = 196, at_data = 228, at_nonce = 484, at_counter = 500, at_address = 504,
                               at_block_count = 506, at_result = 508, at_type = 510;
  static constexpr std::size_t nonce_size = 16;
  static constexpr std::size_t signed_size = frame_size - at_data;

  enum class request : std::uint16_t { program_key = 1, read_counter = 2, write_data = 3, read_data = 4, result = 5 };

  void clear() noexcept { frame_.fill(std::byte{0}); }
  [[nodiscard]] reloco::span<std::byte> part(std::size_t at, std::size_t size) noexcept RELOCO_LIFETIMEBOUND {
    return frame_.as_span().subspan(at, size);
  }
  void put(std::size_t at, std::size_t size, std::uint32_t v) noexcept {
    for (std::size_t i = size; i-- != 0; v >>= 8)
      frame_[at + i] = static_cast<std::byte>(v & 0xFF);
  }
  [[nodiscard]] std::uint32_t get(std::size_t at, std::size_t size) const noexcept {
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < size; ++i)
      v = (v << 8) | std::to_integer<std::uint32_t>(frame_[at + i]);
    return v;
  }

  /** Sends a request with a fresh nonce and receives the answer, which has to have the same. */
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> ask(request r) noexcept {
    reloco::array<std::byte, nonce_size> nonce{};
    RELOCO_RETURN_IF_ERROR(env_.random(nonce));
    part(at_nonce, nonce_size).copy_from(nonce.as_span());
    put(at_type, 2, static_cast<std::uint32_t>(r));
    RELOCO_RETURN_IF_ERROR(transport_.rpmb_send(frame_.as_span(), false));
    RELOCO_RETURN_IF_ERROR(receive(r));
    RELOCO_RETURN_IF_ERROR(authenticate());
    return reloco::ct_eq(part(at_nonce, nonce_size), nonce.as_span()).declassify()
               ? reloco::result<void>()
               : reloco::unexpected(reloco::error::security_violation);
  }

  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> read_result(request r) noexcept {
    clear();
    put(at_type, 2, static_cast<std::uint32_t>(request::result));
    RELOCO_RETURN_IF_ERROR(transport_.rpmb_send(frame_.as_span(), false));
    return receive(r);
  }

  [[nodiscard]] reloco::result<void> receive(request r) noexcept {
    using reloco::error;
    clear();
    RELOCO_RETURN_IF_ERROR(transport_.rpmb_receive(frame_.as_span()));
    if (get(at_type, 2) != static_cast<std::uint32_t>(r) << 8)
      return reloco::unexpected(error::bad_message);
    const std::uint32_t result = get(at_result, 2);
    switch (result & 0x7F) {
    case 0:
      // The highest bit: the write counter is at its end. Reading goes on.
      return r == request::write_data && (result & 0x80) != 0 ? reloco::unexpected(error::no_space)
                                                              : reloco::result<void>();
    case 2:
      return reloco::unexpected(error::security_violation);
    case 3: // the counter: somebody else wrote in between
      return reloco::unexpected((result & 0x80) != 0 ? error::no_space : error::busy);
    case 4:
      return reloco::unexpected(error::out_of_range);
    case 7:
      return reloco::unexpected(error::invalid_state); // no key yet
    default:
      return reloco::unexpected((result & 0x80) != 0 && r == request::write_data ? error::no_space : error::io_error);
    }
  }

  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> sign() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const reloco::sha256_digest mac, env_.mac(part(at_data, signed_size)));
    part(at_mac, mac.size()).copy_from(mac.as_span());
    return {};
  }
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> authenticate() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const reloco::sha256_digest mac, env_.mac(part(at_data, signed_size)));
    return reloco::ct_eq(part(at_mac, mac.size()), mac.as_span()).declassify()
               ? reloco::result<void>()
               : reloco::unexpected(reloco::error::security_violation);
  }

  Transport &transport_;
  const Env &env_;
  reloco::array<std::byte, frame_size> frame_{};
};

} // namespace structo::hw
