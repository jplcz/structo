// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file rpmb.hpp
 * @brief `structo::sim::rpmb`: a packet-level model of an eMMC/UFS Replay Protected Memory Block controller.
 * Frames are the 512-byte JEDEC RPMB data frames; there is no transport (no CMD23/CMD25/CMD18 sequencing, no UFS
 * UPIU): the caller hands over the request frames of one operation and receives the response frames. The backing
 * store is a caller-provided byte span (no allocation, kernel-friendly); authentication uses HMAC-SHA-256 from mbedTLS.
 *
 * Needs mbedTLS (>= 2.x `mbedtls/md.h`), so it is not part of the header-check set (like `crypto/backends/mbedtls.hpp`).
 * See docs/sim_rpmb.md for the rule set.
 *
 * @code
 * structo::sim::rpmb dev;
 * alignas(8) static std::uint8_t backing[128 * 1024];                          // any byte storage the caller owns
 * (void)dev.try_init(backing, structo::sim::rpmb_config{});                // 512 blocks of 256 bytes
 *
 * structo::sim::rpmb_frame req;                                              // build a key-programming request
 * req.set_req_resp(structo::sim::rpmb_req::program_key);
 * req.set_key_mac(key);                                                      // the 32-byte key itself, plain
 * structo::sim::rpmb_frame resp;
 * (void)dev.transact({&req, 1}, {&resp, 1});                                 // writes produce no response frames...
 * req = structo::sim::rpmb_frame{};
 * req.set_req_resp(structo::sim::rpmb_req::read_result);
 * (void)dev.transact({&req, 1}, {&resp, 1});                                 // ...fetch them with a result read
 * @endcode
 */

#include <mbedtls/md.h>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief RPMB request types (`req_resp` field of a request frame). The response type is `request << 8`. */
enum class rpmb_req : std::uint16_t {
  program_key = 0x0001,
  read_counter = 0x0002,
  write_data = 0x0003,
  read_data = 0x0004,
  read_result = 0x0005,
};

/** @brief RPMB result codes (`result` field, low 7 bits; bit 7 = write counter expired). */
enum class rpmb_result : std::uint16_t {
  ok = 0,
  general_failure = 1,
  auth_failure = 2,
  counter_failure = 3,
  address_failure = 4,
  write_failure = 5,
  read_failure = 6,
  key_not_programmed = 7,
};

inline constexpr std::uint16_t rpmb_counter_expired = 0x80;
inline constexpr std::size_t rpmb_frame_size = 512;
inline constexpr std::size_t rpmb_block_size = 256;
inline constexpr std::size_t rpmb_key_size = 32;

/** @brief One 512-byte RPMB frame, big-endian fields at the JEDEC offsets. */
struct rpmb_frame {
  static constexpr std::size_t off_mac = 196;
  static constexpr std::size_t off_data = 228;
  static constexpr std::size_t off_nonce = 484;
  static constexpr std::size_t off_counter = 500;
  static constexpr std::size_t off_address = 504;
  static constexpr std::size_t off_blocks = 506;
  static constexpr std::size_t off_result = 508;
  static constexpr std::size_t off_req_resp = 510;
  static constexpr std::size_t mac_size = 32;
  static constexpr std::size_t data_size = 256;
  static constexpr std::size_t nonce_size = 16;
  static constexpr std::size_t hashed_size = rpmb_frame_size - off_data; ///< bytes covered by the MAC

  reloco::array<std::uint8_t, rpmb_frame_size> bytes{};

  [[nodiscard]] std::uint32_t get16(std::size_t off) const noexcept {
    return (std::uint32_t{bytes[off]} << 8) | bytes[off + 1];
  }
  void set16(std::size_t off, std::uint32_t v) noexcept {
    bytes[off] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
    bytes[off + 1] = static_cast<std::uint8_t>(v & 0xffu);
  }

  [[nodiscard]] std::uint32_t req_resp() const noexcept { return get16(off_req_resp); }
  void set_req_resp(rpmb_req r) noexcept { set16(off_req_resp, static_cast<std::uint32_t>(r)); }
  void set_req_resp_raw(std::uint32_t v) noexcept { set16(off_req_resp, v); }
  [[nodiscard]] std::uint32_t result() const noexcept { return get16(off_result); }
  void set_result(std::uint32_t v) noexcept { set16(off_result, v); }
  [[nodiscard]] std::uint32_t address() const noexcept { return get16(off_address); }
  void set_address(std::uint32_t v) noexcept { set16(off_address, v); }
  [[nodiscard]] std::uint32_t block_count() const noexcept { return get16(off_blocks); }
  void set_block_count(std::uint32_t v) noexcept { set16(off_blocks, v); }

  [[nodiscard]] std::uint32_t write_counter() const noexcept {
    return (get16(off_counter) << 16) | get16(off_counter + 2);
  }
  void set_write_counter(std::uint32_t v) noexcept {
    set16(off_counter, v >> 16);
    set16(off_counter + 2, v & 0xffffu);
  }

  void set_key_mac(reloco::span<const std::uint8_t> m) noexcept { copy_in(off_mac, mac_size, m); }
  void set_data(reloco::span<const std::uint8_t> d) noexcept { copy_in(off_data, data_size, d); }
  void set_nonce(reloco::span<const std::uint8_t> n) noexcept { copy_in(off_nonce, nonce_size, n); }

  [[nodiscard]] reloco::span<const std::uint8_t> key_mac() const & noexcept RELOCO_LIFETIMEBOUND {
    return bytes.static_subspan<off_mac, mac_size>();
  }
  [[nodiscard]] reloco::span<const std::uint8_t> data() const & noexcept RELOCO_LIFETIMEBOUND {
    return bytes.static_subspan<off_data, data_size>();
  }
  [[nodiscard]] reloco::span<const std::uint8_t> nonce() const & noexcept RELOCO_LIFETIMEBOUND {
    return bytes.static_subspan<off_nonce, nonce_size>();
  }
  [[nodiscard]] reloco::span<const std::uint8_t> hashed() const & noexcept RELOCO_LIFETIMEBOUND {
    return bytes.static_subspan<off_data, hashed_size>();
  }
  [[nodiscard]] reloco::span<const std::uint8_t> key_mac() const && = delete;
  [[nodiscard]] reloco::span<const std::uint8_t> data() const && = delete;
  [[nodiscard]] reloco::span<const std::uint8_t> nonce() const && = delete;
  [[nodiscard]] reloco::span<const std::uint8_t> hashed() const && = delete;

private:
  void copy_in(std::size_t off, std::size_t n, reloco::span<const std::uint8_t> src) noexcept {
    for (std::size_t i = 0; i < n; ++i)
      bytes[off + i] = i < src.size() ? src[i] : std::uint8_t{0};
  }
};

/** @brief Device parameters. */
struct rpmb_config {
  std::size_t max_blocks = 32;         ///< Largest block count accepted in one write/read request.
};

namespace detail {

/** @brief HMAC-SHA-256 over several pieces. */
class rpmb_hmac {
public:
  rpmb_hmac() noexcept {
    RELOCO_UNSAFE("ctx_ is this object's own") { mbedtls_md_init(&ctx_); }
  }
  ~rpmb_hmac() {
    RELOCO_UNSAFE("ctx_ is this object's own, set up by the constructor") { mbedtls_md_free(&ctx_); }
  }
  rpmb_hmac(const rpmb_hmac &) = delete;
  rpmb_hmac &operator=(const rpmb_hmac &) = delete;

  [[nodiscard]] bool start(reloco::span<const std::uint8_t> key) noexcept {
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (info == nullptr)
      return false;
    RELOCO_UNSAFE("info is one of the library's own, and the key is as long as its span") {
      return mbedtls_md_setup(&ctx_, info, 1) == 0 && mbedtls_md_hmac_starts(&ctx_, key.data(), key.size()) == 0;
    }
  }
  [[nodiscard]] bool update(reloco::span<const std::uint8_t> d) noexcept {
    RELOCO_UNSAFE("the data is as long as its span") { return mbedtls_md_hmac_update(&ctx_, d.data(), d.size()) == 0; }
  }
  [[nodiscard]] bool finish(reloco::array<std::uint8_t, 32> &out) noexcept {
    RELOCO_UNSAFE("out holds 32 bytes, SHA-256's digest size, the algorithm start() set the context up with") {
      return mbedtls_md_hmac_finish(&ctx_, out.data()) == 0;
    }
  }

private:
  mbedtls_md_context_t ctx_{};
};

} // namespace detail

/** @brief RPMB model. Owns its storage; neither copyable nor movable. Call `try_init()` first. */
class RELOCO_OWNER rpmb {
public:
  rpmb() noexcept = default;
  rpmb(const rpmb &) = delete;
  rpmb &operator=(const rpmb &) = delete;
  rpmb(rpmb &&) = delete;
  rpmb &operator=(rpmb &&) = delete;

  /** @brief Binds @p storage (zeroed here; must outlive the model) and erases the key and counter. The partition
   * size is `storage.size()` rounded down to whole 256-byte blocks. Fails with `invalid_argument` for less than one
   * block, more than 65536 blocks, or `max_blocks == 0`. */
  [[nodiscard]] reloco::result<void> try_init(reloco::span<std::uint8_t> storage RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                              const rpmb_config &cfg) noexcept {
    const std::size_t blocks = storage.size() / rpmb_block_size;
    if (blocks == 0 || blocks > 0x10000 || cfg.max_blocks == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    store_ = storage.subspan(0, blocks * rpmb_block_size);
    blocks_ = blocks;
    max_blocks_ = cfg.max_blocks;
    factory_reset();
    return {};
  }

  /** @brief Returns to the unprogrammed state: key erased, counter 0, storage zeroed. */
  void factory_reset() noexcept {
    store_.fill(0);
    key_ = {};
    key_set_ = false;
    counter_ = 0;
    pending_ = false;
  }

  [[nodiscard]] bool key_programmed() const noexcept { return key_set_; }

  /** @brief Simulator back door: installs @p key (exactly 32 bytes) as if programmed over the protocol, replacing
   * any existing key. The write counter is kept. Fails with `invalid_argument` for another length. */
  [[nodiscard]] reloco::result<void> try_set_key(reloco::span<const std::uint8_t> key) noexcept {
    if (key.size() != rpmb_key_size)
      return reloco::unexpected(reloco::error::invalid_argument);
    for (std::size_t i = 0; i < rpmb_key_size; ++i)
      key_[i] = key[i];
    key_set_ = true;
    return {};
  }

  /** @brief Simulator back door: copies the key into @p out (exactly 32 bytes). Fails with `not_found` if no key
   * is programmed, `invalid_argument` for another length. */
  [[nodiscard]] reloco::result<void> try_get_key(reloco::span<std::uint8_t> out) const noexcept {
    if (out.size() != rpmb_key_size)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (!key_set_)
      return reloco::unexpected(reloco::error::not_found);
    for (std::size_t i = 0; i < rpmb_key_size; ++i)
      out[i] = key_[i];
    return {};
  }

  /** @brief Simulator back door: forgets the key (the device is unprogrammed again; storage and counter kept). */
  void clear_key() noexcept {
    key_ = {};
    key_set_ = false;
  }
  [[nodiscard]] std::uint32_t write_counter() const noexcept { return counter_; }
  [[nodiscard]] std::size_t block_count() const noexcept { return blocks_; }
  [[nodiscard]] std::size_t max_blocks() const noexcept { return max_blocks_; }
  [[nodiscard]] std::size_t size_bytes() const noexcept { return blocks_ * rpmb_block_size; }

  /** @brief Makes the next data write fail with `rpmb_result::write_failure` (nothing stored, counter kept). */
  void inject_write_failure(bool on) noexcept { fail_write_ = on; }

  /** @brief Test back door: forces the write counter (e.g. to `0xFFFFFFFF` to test expiry). */
  void set_write_counter(std::uint32_t v) noexcept { counter_ = v; }

  /** @brief Test back door: copies raw (unauthenticated) storage out. Fails with `out_of_range`. */
  [[nodiscard]] reloco::result<void> try_peek(std::size_t block, reloco::span<std::uint8_t> out) const noexcept {
    if (block >= blocks_)
      return reloco::unexpected(reloco::error::out_of_range);
    const std::size_t off = reloco::saturating_product(block, rpmb_block_size);
    if (off > store_.size() || out.size() > store_.size() - off)
      return reloco::unexpected(reloco::error::out_of_range);
    for (std::size_t i = 0; i < out.size(); ++i)
      out[i] = store_[off + i];
    return {};
  }

  /** @brief Test back door: corrupts one byte of storage (simulates tampering/bit rot). */
  [[nodiscard]] reloco::result<void> try_poke(std::size_t byte_offset, std::uint8_t v) noexcept {
    if (byte_offset >= store_.size())
      return reloco::unexpected(reloco::error::out_of_range);
    store_[byte_offset] = v;
    return {};
  }

  /** @brief Processes one operation. @p request holds its frames (1 for everything except `write_data`, which has
   * `block_count` frames); @p response receives the reply. Returns the number of response frames (0 for requests
   * whose outcome is fetched with `read_result`: `program_key` and `write_data`).
   *
   * Errors (the device was not touched): `not_initialized` before `try_init`, `invalid_argument` for an empty
   * request or an unknown request type, `capacity_exceeded` if @p response is too small, `io_error` if the HMAC
   * backend failed. Protocol-level failures are reported *in-band* through the frame's `result` field. */
  [[nodiscard]] reloco::result<std::size_t> transact(reloco::span<const rpmb_frame> request,
                                                     reloco::span<rpmb_frame> response) noexcept {
    if (blocks_ == 0)
      return reloco::unexpected(reloco::error::not_initialized);
    if (request.size() == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    switch (request[0].req_resp()) {
    case static_cast<std::uint32_t>(rpmb_req::program_key):
      return do_program_key(request[0]);
    case static_cast<std::uint32_t>(rpmb_req::read_counter):
      return do_read_counter(request[0], response);
    case static_cast<std::uint32_t>(rpmb_req::write_data):
      return do_write(request);
    case static_cast<std::uint32_t>(rpmb_req::read_data):
      return do_read(request[0], response);
    case static_cast<std::uint32_t>(rpmb_req::read_result):
      return do_read_result(response);
    default:
      return reloco::unexpected(reloco::error::invalid_argument);
    }
  }

private:
  using mac_t = reloco::array<std::uint8_t, 32>;

  [[nodiscard]] static std::uint32_t code(rpmb_result r) noexcept { return static_cast<std::uint32_t>(r); }
  [[nodiscard]] std::uint32_t with_expiry(rpmb_result r) const noexcept {
    return code(r) | (counter_ == 0xffff'ffffu ? rpmb_counter_expired : 0u);
  }

  [[nodiscard]] reloco::result<std::size_t> finish_write(rpmb_req type, rpmb_result r, std::uint32_t address) noexcept {
    pending_ = true;
    pending_type_ = static_cast<std::uint32_t>(type) << 8;
    pending_result_ = with_expiry(r);
    pending_address_ = address;
    return std::size_t{0};
  }

  /** MAC over the hashed part of every frame in @p frames, keyed with the programmed key. */
  [[nodiscard]] bool mac_of(reloco::span<const rpmb_frame> frames, mac_t &out) const noexcept {
    detail::rpmb_hmac h;
    if (!h.start(reloco::span<const std::uint8_t>(key_)))
      return false;
    for (std::size_t i = 0; i < frames.size(); ++i)
      if (!h.update(frames[i].hashed()))
        return false;
    return h.finish(out);
  }

  [[nodiscard]] static bool equal(reloco::span<const std::uint8_t> a, const mac_t &b) noexcept {
    std::uint32_t diff = a.size() == b.size() ? 0u : 1u;
    for (std::size_t i = 0; i < b.size() && i < a.size(); ++i)
      diff |= std::uint32_t{a[i]} ^ std::uint32_t{b[i]};
    return diff == 0;
  }

  [[nodiscard]] reloco::result<std::size_t> do_program_key(const rpmb_frame &f) noexcept {
    if (key_set_)
      return finish_write(rpmb_req::program_key, rpmb_result::general_failure, 0);
    const auto k = f.key_mac();
    for (std::size_t i = 0; i < rpmb_key_size; ++i)
      key_[i] = k[i];
    key_set_ = true;
    return finish_write(rpmb_req::program_key, rpmb_result::ok, 0);
  }

  [[nodiscard]] reloco::result<std::size_t> do_read_counter(const rpmb_frame &q, reloco::span<rpmb_frame> resp) noexcept {
    if (resp.size() < 1)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    rpmb_frame &r = resp[0];
    r = rpmb_frame{};
    r.set_req_resp_raw(static_cast<std::uint32_t>(rpmb_req::read_counter) << 8);
    r.set_nonce(q.nonce());
    if (!key_set_) {
      r.set_result(code(rpmb_result::key_not_programmed));
      return std::size_t{1};
    }
    r.set_write_counter(counter_);
    r.set_result(with_expiry(rpmb_result::ok));
    mac_t m{};
    if (!mac_of(reloco::span<const rpmb_frame>(&r, 1), m))
      return reloco::unexpected(reloco::error::io_error);
    r.set_key_mac(m);
    return std::size_t{1};
  }

  [[nodiscard]] reloco::result<std::size_t> do_write(reloco::span<const rpmb_frame> req) noexcept {
    const rpmb_frame &first = req[0];
    const std::size_t n = first.block_count();
    const std::uint32_t addr = first.address();
    constexpr auto type = rpmb_req::write_data;
    if (n == 0 || n > max_blocks_ || req.size() < n)
      return finish_write(type, rpmb_result::general_failure, addr);
    if (!key_set_)
      return finish_write(type, rpmb_result::key_not_programmed, addr);
    if (std::size_t{addr} + n > blocks_)
      return finish_write(type, rpmb_result::address_failure, addr);
    if (counter_ == 0xffff'ffffu)
      return finish_write(type, rpmb_result::write_failure, addr);
    mac_t m{};
    if (!mac_of(req.subspan(0, n), m))
      return reloco::unexpected(reloco::error::io_error);
    if (!equal(req[n - 1].key_mac(), m))
      return finish_write(type, rpmb_result::auth_failure, addr);
    if (first.write_counter() != counter_)
      return finish_write(type, rpmb_result::counter_failure, addr);
    if (fail_write_) {
      fail_write_ = false;
      return finish_write(type, rpmb_result::write_failure, addr);
    }
    for (std::size_t b = 0; b < n; ++b) {
      const auto d = req[b].data();
      const std::size_t off = (std::size_t{addr} + b) * rpmb_block_size;
      for (std::size_t i = 0; i < rpmb_block_size; ++i)
        store_[off + i] = d[i];
    }
    ++counter_;
    return finish_write(type, rpmb_result::ok, addr);
  }

  [[nodiscard]] reloco::result<std::size_t> do_read(const rpmb_frame &q, reloco::span<rpmb_frame> resp) noexcept {
    const std::size_t n = q.block_count();
    const std::uint32_t addr = q.address();
    const std::size_t out_n = (n == 0 || n > max_blocks_) ? 1 : n;
    if (resp.size() < out_n)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    for (std::size_t b = 0; b < out_n; ++b) {
      rpmb_frame &r = resp[b];
      r = rpmb_frame{};
      r.set_req_resp_raw(static_cast<std::uint32_t>(rpmb_req::read_data) << 8);
      r.set_nonce(q.nonce());
      r.set_address(addr);
      r.set_block_count(q.block_count());
    }
    rpmb_result res = rpmb_result::ok;
    if (n == 0 || n > max_blocks_)
      res = rpmb_result::general_failure;
    else if (!key_set_)
      res = rpmb_result::key_not_programmed;
    else if (std::size_t{addr} + n > blocks_)
      res = rpmb_result::address_failure;
    if (res != rpmb_result::ok) {
      resp[0].set_result(code(res));
      return std::size_t{1};
    }
    for (std::size_t b = 0; b < n; ++b) {
      rpmb_frame &r = resp[b];
      const std::size_t off = (std::size_t{addr} + b) * rpmb_block_size;
      reloco::array<std::uint8_t, rpmb_block_size> tmp{};
      for (std::size_t i = 0; i < rpmb_block_size; ++i)
        tmp[i] = store_[off + i];
      r.set_data(tmp);
      r.set_write_counter(counter_);
      r.set_result(with_expiry(rpmb_result::ok));
    }
    mac_t m{};
    if (!mac_of(resp.subspan(0, n), m))
      return reloco::unexpected(reloco::error::io_error);
    resp[n - 1].set_key_mac(m);
    return n;
  }

  [[nodiscard]] reloco::result<std::size_t> do_read_result(reloco::span<rpmb_frame> resp) noexcept {
    if (resp.size() < 1)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    rpmb_frame &r = resp[0];
    r = rpmb_frame{};
    if (!pending_) {
      r.set_req_resp_raw(0);
      r.set_result(code(rpmb_result::general_failure));
      return std::size_t{1};
    }
    r.set_req_resp_raw(pending_type_);
    r.set_result(pending_result_);
    r.set_address(pending_address_);
    if (pending_type_ == (static_cast<std::uint32_t>(rpmb_req::write_data) << 8)) {
      r.set_write_counter(counter_);
      if (key_set_) {
        mac_t m{};
        if (!mac_of(reloco::span<const rpmb_frame>(&r, 1), m))
          return reloco::unexpected(reloco::error::io_error);
        r.set_key_mac(m);
      }
    }
    return std::size_t{1};
  }

  reloco::span<std::uint8_t> store_;
  reloco::array<std::uint8_t, rpmb_key_size> key_{};
  std::size_t blocks_ = 0;
  std::size_t max_blocks_ = 0;
  std::uint32_t counter_ = 0;
  std::uint32_t pending_type_ = 0;
  std::uint32_t pending_result_ = 0;
  std::uint32_t pending_address_ = 0;
  bool key_set_ = false;
  bool pending_ = false;
  bool fail_write_ = false;
};

} // namespace structo::sim
