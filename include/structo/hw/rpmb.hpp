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
 * struct my_transport { // frames of 512 bytes, to or from the RPMB partition
 *   // eMMC: CMD23 for the blocks, with the reliable write bit if `reliable`, then CMD25. UFS: SECURITY PROTOCOL OUT.
 *   reloco::result<void> rpmb_send(reloco::span<const std::byte> frames, bool reliable) noexcept;
 *   // eMMC: CMD23 for the blocks, then CMD18. UFS: SECURITY PROTOCOL IN.
 *   reloco::result<void> rpmb_receive(reloco::span<std::byte> frames) noexcept;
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
 * **Several blocks at once** take about as long as one, and are written all or not at all: `write(first, data, frames)`
 * and `read(first, out, frames)`, with room for the frames from you. `most_written()` and `most_read()` tell how many.
 * They are 1 unless these are there, too:
 *
 * @code
 * std::size_t my_transport::rpmb_most_written() const noexcept; // blocks that the device writes all or not at all
 * std::size_t my_transport::rpmb_most_read() const noexcept;
 * // The HMAC of bytes 228 to 511 of each frame, one after the other. rpmb_key has it.
 * reloco::result<reloco::sha256_digest> my_env::mac_frames(reloco::span<const std::byte> frames) const noexcept;
 * @endcode
 *
 * Some controllers fail with more than one block. If that happens, and one block works, both numbers become 1. So look
 * at `most_written()` again after an error, and do not rely on more than one block for anything but speed.
 *
 * **A write that failed can still be done later**, and not only by chance: who sits between the host and the device can
 * keep it, say that it failed, and let it through at any time before the next write, even after a restart
 * (CVE-2020-13799). So:
 * - After an error, do not take the block for what it was, nor for what it should be. Write it again, or write anything
 *   else: once a write succeeded, all those before it are done or never will be. Then read.
 * - After a start, the same holds for what the last run may have left: write something before you trust what you read.
 *   To write back what is there is enough.
 * - `write` itself cannot be deceived: when an older write can be under way, it looks at what is there in the end.
 *
 * The write counter is kept between writes. Other users of the same device are noticed, and cost one more try.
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
#include <reloco/optional.hpp>
#include <reloco/secret.hpp>
#include <reloco/secure_wipe.hpp>
#include <reloco/span.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <type_traits>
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
  [[nodiscard]] reloco::result<reloco::sha256_digest> mac_frames(reloco::span<const std::byte> frames) const noexcept {
    reloco::hmac_sha256_hasher h(key_.expose().as_span());
    for (; frames.size() >= 512; frames = frames.subspan(512))
      h.update(frames.subspan(228, 284));
    return h.finish();
  }

private:
  reloco::secret<bytes> key_;
};

namespace detail {

template <typename T, typename = void> struct rpmb_sends_many : std::false_type {};
template <typename T>
struct rpmb_sends_many<T, std::void_t<decltype(std::declval<const T &>().rpmb_most_written()),
                                      decltype(std::declval<const T &>().rpmb_most_read())>> : std::true_type {};
template <typename E, typename = void> struct rpmb_signs_many : std::false_type {};
template <typename E>
struct rpmb_signs_many<E, std::void_t<decltype(std::declval<const E &>().mac_frames(reloco::span<const std::byte>()))>>
    : std::true_type {};

/** @brief One frame: numbers have their highest byte first. */
struct rpmb_frame_layout {
  static constexpr std::size_t frame_size = 512, block_size = 256, nonce_size = 16;
  static constexpr std::size_t at_mac = 196, at_data = 228, at_nonce = 484, at_counter = 500, at_address = 504,
                               at_block_count = 506, at_result = 508, at_type = 510;
  static constexpr std::size_t signed_size = frame_size - at_data;

  static void put(reloco::span<std::byte> frame, std::size_t at, std::size_t size, std::uint32_t v) noexcept {
    for (std::size_t i = size; i-- != 0; v >>= 8)
      frame[at + i] = static_cast<std::byte>(v & 0xFF);
  }
  [[nodiscard]] static std::uint32_t get(reloco::span<const std::byte> frame, std::size_t at,
                                         std::size_t size) noexcept {
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < size; ++i)
      v = (v << 8) | std::to_integer<std::uint32_t>(frame[at + i]);
    return v;
  }
};

enum class rpmb_request : std::uint16_t {
  program_key = 1,
  read_counter = 2,
  write_data = 3,
  read_data = 4,
  result = 5
};

/** @brief The protocol of `rpmb`, with frames in the memory of its caller. */
template <typename Transport, typename Env> class RELOCO_POINTER rpmb_link : rpmb_frame_layout {
public:
  static constexpr bool many = rpmb_sends_many<Transport>::value && rpmb_signs_many<Env>::value;

  rpmb_link(Transport &transport RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND) noexcept
      : transport_(transport), env_(env) {}

  [[nodiscard]] std::size_t most(bool written) const noexcept {
    if constexpr (many) {
      if (!one_only_)
        return std::max<std::size_t>(written ? transport_.rpmb_most_written() : transport_.rpmb_most_read(), 1);
    }
    return 1;
  }

  /** @brief Asks the device for the counter; @p frame has room for one. */
  [[nodiscard]] reloco::result<std::uint32_t> ask_counter(reloco::span<std::byte> frame) noexcept {
    frame.fill(std::byte{0});
    RELOCO_RETURN_IF_ERROR(ask(rpmb_request::read_counter, frame.first(frame_size), frame));
    return get(frame, at_counter, 4);
  }

  [[nodiscard]] reloco::result<void> read(std::uint16_t first, reloco::span<std::byte> out,
                                          reloco::span<std::byte> frames) noexcept {
    RELOCO_RETURN_IF_ERROR(check(first, out.size(), frames.size()));
    for (std::size_t done = 0; done < out.size();) {
      RELOCO_ASSIGN_OR_RETURN(const std::size_t count, fetch_some(first, done, out.size(), frames));
      for (std::size_t i = 0; i < count; ++i, done += block_size)
        out.subspan(done, block_size).copy_from(frames.subspan(i * frame_size + at_data, block_size));
    }
    return {};
  }

  [[nodiscard]] reloco::result<void> write(std::uint16_t first, reloco::span<const std::byte> data,
                                           reloco::span<std::byte> frames) noexcept {
    RELOCO_RETURN_IF_ERROR(check(first, data.size(), frames.size()));
    if (data.size() / block_size > most(true) || frames.size() / frame_size < data.size() / block_size)
      return reloco::unexpected(reloco::error::invalid_argument);
    const auto mine = frames.first(data.size() / block_size * frame_size);
    reloco::error why = reloco::error::busy;
    for (unsigned tries = 0; tries < 3; ++tries) {
      if (!counter_) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint32_t now, ask_counter(mine.first(frame_size)));
        counter_ = now;
      }
      const std::uint32_t count = *counter_;
      const bool alone = settled_;
      // Until the answer says something else, this one can be done at any time.
      counter_.reset();
      settled_ = false;
      if (const auto done = write_once(first, data, mine, count); !done) {
        why = done.error();
        if (is_final(why))
          break;
        continue; // with the same frames, unless the counter has moved: then nobody can use these any more
      }
      // The counter has moved, so none of the writes before can be done any more.
      counter_ = count + 1;
      settled_ = true;
      if (alone)
        return {};
      // But it may have been one of them that moved it, and not this one.
      RELOCO_ASSIGN_OR_RETURN(const bool same, holds(first, data, mine));
      if (same)
        return {};
    }
    if (!is_final(why) && data.size() > block_size && ask_counter(mine.first(frame_size)))
      one_only_ = true; // the device is there, and understands one block
    return reloco::unexpected(why);
  }

  [[nodiscard]] reloco::result<void> program_key(reloco::span<const std::byte> key,
                                                 reloco::span<std::byte> frame) noexcept {
    frame.fill(std::byte{0});
    frame.subspan(at_mac, key.size()).copy_from(key);
    put(frame, at_type, 2, static_cast<std::uint32_t>(rpmb_request::program_key));
    const auto sent = transport_.rpmb_send(frame, true);
    reloco::secure_wipe(frame);
    if (!sent)
      return sent;
    return read_result(rpmb_request::program_key, frame);
  }

private:
  /** To try again changes nothing. */
  [[nodiscard]] static bool is_final(reloco::error e) noexcept {
    return e == reloco::error::invalid_state || e == reloco::error::no_space || e == reloco::error::out_of_range;
  }
  [[nodiscard]] static reloco::result<void> check(std::uint16_t first, std::size_t bytes, std::size_t room) noexcept {
    const std::size_t count = bytes / block_size;
    if (count == 0 || bytes % block_size != 0 || room < frame_size)
      return reloco::unexpected(reloco::error::invalid_argument);
    return count > 0x10000U - first ? reloco::unexpected(reloco::error::out_of_range) : reloco::result<void>();
  }

  /** Reads blocks into @p frames, which have as many. */
  [[nodiscard]] reloco::result<void> fetch(std::uint16_t first, reloco::span<std::byte> frames) noexcept {
    const auto frame = frames.first(frame_size);
    frame.fill(std::byte{0});
    put(frame, at_address, 2, first);
    put(frame, at_block_count, 2, static_cast<std::uint32_t>(frames.size() / frame_size));
    RELOCO_RETURN_IF_ERROR(ask(rpmb_request::read_data, frame, frames));
    return get(frame, at_address, 2) == first ? reloco::result<void>()
                                              : reloco::unexpected(reloco::error::security_violation);
  }
  /** Reads as many blocks as it can behind @p done bytes of @p size, and tells how many. */
  [[nodiscard]] reloco::result<std::size_t> fetch_some(std::uint16_t first, std::size_t done, std::size_t size,
                                                       reloco::span<std::byte> frames) noexcept {
    const std::size_t count = std::min({most(false), (size - done) / block_size, frames.size() / frame_size});
    const auto at = static_cast<std::uint16_t>(first + done / block_size);
    const auto some = fetch(at, frames.first(count * frame_size));
    if (some)
      return count;
    if (count == 1 || is_final(some.error()))
      return reloco::unexpected(some.error());
    RELOCO_RETURN_IF_ERROR(fetch(at, frames.first(frame_size)));
    one_only_ = true;
    return std::size_t{1};
  }
  /** Whether the device has @p data from block @p first on. */
  [[nodiscard]] reloco::result<bool> holds(std::uint16_t first, reloco::span<const std::byte> data,
                                           reloco::span<std::byte> frames) noexcept {
    for (std::size_t done = 0; done < data.size();) {
      RELOCO_ASSIGN_OR_RETURN(const std::size_t count, fetch_some(first, done, data.size(), frames));
      for (std::size_t i = 0; i < count; ++i, done += block_size)
        if (frames.subspan(i * frame_size + at_data, block_size).compare(data.subspan(done, block_size)) != 0)
          return false;
    }
    return true;
  }

  [[nodiscard]] reloco::result<void> write_once(std::uint16_t first, reloco::span<const std::byte> data,
                                                reloco::span<std::byte> frames, std::uint32_t count) noexcept {
    frames.fill(std::byte{0});
    const std::size_t blocks = data.size() / block_size;
    for (std::size_t i = 0; i < blocks; ++i) {
      const auto frame = frames.subspan(i * frame_size, frame_size);
      frame.subspan(at_data, block_size).copy_from(data.subspan(i * block_size, block_size));
      put(frame, at_counter, 4, count);
      put(frame, at_address, 2, first);
      put(frame, at_block_count, 2, static_cast<std::uint32_t>(blocks));
      put(frame, at_type, 2, static_cast<std::uint32_t>(rpmb_request::write_data));
    }
    RELOCO_ASSIGN_OR_RETURN(const reloco::sha256_digest mac, mac_of(frames));
    frames.last(frame_size).subspan(at_mac, mac.size()).copy_from(mac.as_span());
    RELOCO_RETURN_IF_ERROR(transport_.rpmb_send(frames, true));
    const auto answer = frames.first(frame_size);
    RELOCO_RETURN_IF_ERROR(read_result(rpmb_request::write_data, answer));
    RELOCO_RETURN_IF_ERROR(authenticate(answer));
    // One more than before, or this is the answer to another write.
    if (get(answer, at_address, 2) != first || get(answer, at_counter, 4) != count + 1)
      return reloco::unexpected(reloco::error::security_violation);
    return {};
  }

  /** Sends a request with a fresh nonce and receives the answer, which has to have the same. @p frame is in front of
   * @p answer. */
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> ask(rpmb_request r, reloco::span<std::byte> frame,
                                                         reloco::span<std::byte> answer) noexcept {
    reloco::array<std::byte, nonce_size> nonce{};
    RELOCO_RETURN_IF_ERROR(env_.random(nonce));
    frame.subspan(at_nonce, nonce_size).copy_from(nonce.as_span());
    put(frame, at_type, 2, static_cast<std::uint32_t>(r));
    RELOCO_RETURN_IF_ERROR(transport_.rpmb_send(frame, false));
    RELOCO_RETURN_IF_ERROR(receive(r, answer));
    RELOCO_RETURN_IF_ERROR(authenticate(answer));
    return reloco::ct_eq(answer.last(frame_size).subspan(at_nonce, nonce_size), nonce.as_span()).declassify()
               ? reloco::result<void>()
               : reloco::unexpected(reloco::error::security_violation);
  }

  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> read_result(rpmb_request r,
                                                                 reloco::span<std::byte> frame) noexcept {
    frame.fill(std::byte{0});
    put(frame, at_type, 2, static_cast<std::uint32_t>(rpmb_request::result));
    RELOCO_RETURN_IF_ERROR(transport_.rpmb_send(frame, false));
    return receive(r, frame);
  }

  [[nodiscard]] reloco::result<void> receive(rpmb_request r, reloco::span<std::byte> frames) noexcept {
    frames.fill(std::byte{0});
    RELOCO_RETURN_IF_ERROR(transport_.rpmb_receive(frames));
    for (auto rest = frames; !rest.empty(); rest = rest.subspan(frame_size))
      RELOCO_RETURN_IF_ERROR(judge(r, rest.first(frame_size)));
    return {};
  }
  /** What the answer says about what was asked. */
  [[nodiscard]] static reloco::result<void> judge(rpmb_request r, reloco::span<const std::byte> frame) noexcept {
    using reloco::error;
    if (get(frame, at_type, 2) != static_cast<std::uint32_t>(r) << 8)
      return reloco::unexpected(error::bad_message);
    const std::uint32_t result = get(frame, at_result, 2);
    const bool is_write = r == rpmb_request::write_data;
    switch (result & 0x7F) {
    case 0:
      // The highest bit: the write counter is at its end. Reading goes on.
      return is_write && (result & 0x80) != 0 ? reloco::unexpected(error::no_space) : reloco::result<void>();
    case 2:
      return reloco::unexpected(error::security_violation);
    case 3: // the counter: somebody else wrote in between
      return reloco::unexpected((result & 0x80) != 0 ? error::no_space : error::busy);
    case 4:
      return reloco::unexpected(error::out_of_range);
    case 7:
      return reloco::unexpected(error::invalid_state); // no key yet
    default:
      return reloco::unexpected((result & 0x80) != 0 && is_write ? error::no_space : error::io_error);
    }
  }

  [[nodiscard]] reloco::result<reloco::sha256_digest> mac_of(reloco::span<const std::byte> frames) const noexcept {
    if constexpr (many) {
      if (frames.size() > frame_size)
        return env_.mac_frames(frames);
    }
    return env_.mac(frames.subspan(at_data, signed_size));
  }
  [[nodiscard]] RELOCO_NOINLINE reloco::result<void> authenticate(reloco::span<const std::byte> frames) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const reloco::sha256_digest mac, mac_of(frames));
    return reloco::ct_eq(frames.last(frame_size).subspan(at_mac, mac.size()), mac.as_span()).declassify()
               ? reloco::result<void>()
               : reloco::unexpected(reloco::error::security_violation);
  }

  Transport &transport_;
  const Env &env_;
  reloco::optional<std::uint32_t> counter_{}; ///< What the device has, if that is known.
  bool settled_ = false;                      ///< No write from before can be done any more.
  bool one_only_ = false;                     ///< More than one block at once does not work here.
};

} // namespace detail

template <typename Transport, typename Env> class RELOCO_POINTER rpmb {
public:
  static constexpr std::size_t block_size = 256;
  static constexpr std::size_t frame_size = 512;

  rpmb(Transport &transport RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND) noexcept
      : link_(transport, env) {}

  /** @brief How many blocks one `write` can have, which are written all or not at all. */
  [[nodiscard]] std::size_t most_written() const noexcept { return link_.most(true); }
  /** @brief How many blocks are read at once. */
  [[nodiscard]] std::size_t most_read() const noexcept { return link_.most(false); }

  /**
   * @brief How many writes there were: this also tells whether the key is right (`security_violation` if not), and
   * whether there is one (`invalid_state` if not).
   */
  [[nodiscard]] reloco::result<std::uint32_t> write_counter() noexcept { return link_.ask_counter(frame_); }

  /** @brief Reads block @p block, and makes sure that it is what the device has now. */
  [[nodiscard]] reloco::result<void> read(std::uint16_t block, reloco::span<std::byte> out) noexcept {
    return out.size() == block_size ? link_.read(block, out, frame_)
                                    : reloco::unexpected(reloco::error::invalid_argument);
  }
  /** @brief Reads as many blocks as @p out has room for, in as few pieces as the device and @p frames allow: 512 bytes
   * for each block of a piece. */
  [[nodiscard]] reloco::result<void> read(std::uint16_t first, reloco::span<std::byte> out,
                                          reloco::span<std::byte> frames) noexcept {
    return link_.read(first, out, frames);
  }

  /** @brief Writes block @p block. `no_space` if the device has counted 2^32 writes: it takes none any more. After any
   * error it can still be done later: see above. */
  [[nodiscard]] reloco::result<void> write(std::uint16_t block, reloco::span<const std::byte> data) noexcept {
    return data.size() == block_size ? link_.write(block, data, frame_)
                                     : reloco::unexpected(reloco::error::invalid_argument);
  }
  /** @brief Writes all blocks of @p data, at most `most_written()`, or none. @p frames: 512 bytes for each, not those
   * of @p data. */
  [[nodiscard]] reloco::result<void> write(std::uint16_t first, reloco::span<const std::byte> data,
                                           reloco::span<std::byte> frames) noexcept {
    return link_.write(first, data, frames);
  }

  /** @brief Sets the key, which cannot be undone, and which the device allows once. */
  [[nodiscard]] reloco::result<void> program_key(reloco::span<const std::byte> key) noexcept {
    return key.size() == 32 ? link_.program_key(key, frame_) : reloco::unexpected(reloco::error::invalid_argument);
  }

private:
  detail::rpmb_link<Transport, Env> link_;
  reloco::array<std::byte, frame_size> frame_{};
};

} // namespace structo::hw
