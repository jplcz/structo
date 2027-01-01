#pragma once

/**
 * @file reloco_ipc_ring.hpp
 * @brief C++ RAII / zero-copy wrapper around `reloco_ipc_ring.h`'s
 * lock-free, single-producer/single-consumer (SPSC) cross-process byte
 * ring buffer.
 *
 * @details
 * `ipc_producer`/`ipc_consumer` mount the same `reloco_ipc_spsc_page`
 * shared memory page `reloco_ipc_ring.h` defines (`create()` wraps
 * `reloco_ipc_producer_init()`/`reloco_ipc_consumer_init()`, returning a
 * `result<T>`/`expected<T, error>` instead of an `int` status code), and
 * offer two ways to move bytes:
 * - `try_write()`/`try_read()`: a thin, copying wrapper over
 *   `reloco_ipc_try_write()`/`reloco_ipc_try_read()`.
 * - `begin_write()`/`begin_read()`: a zero-copy transaction
 *   (`write_tx`/`read_tx`) exposing up to two contiguous `span`s (a
 *   wrap-around write/read straddles the end of the payload region as
 *   two chunks) to fill/consume in place, followed by an explicit
 *   `commit()`/`consume(bytes)` call that publishes exactly how many of
 *   those bytes were actually used. `commit()`/`consume()` consume the
 *   transaction (`std::move(tx).commit(n)`, Rust: `commit(self)`), so
 *   reloco-tidy reports any use of it afterwards; a transaction dropped
 *   without one publishes nothing.
 *
 * See `reloco_ipc_ring.h`'s own file-level documentation for the full
 * threat model, preconditions, and invariants (power-of-two capacity,
 * SPSC-only, acquire/release discipline, all-or-nothing transfers) --
 * they apply identically here, since this wrapper is a thin layer over
 * the same underlying page and functions.
 *
 * @warning **ODR (One Definition Rule):** `RELOCO_ENABLE_FAULT_INJECTION`
 * changes the *body* of `ipc_producer::write_slices()`/
 * `ipc_consumer::read_slices()` below (adding fault-point calls); as
 * implicitly-inline member functions they have external/vague linkage,
 * so every translation unit in the same program that includes this
 * header must define `RELOCO_ENABLE_FAULT_INJECTION` identically (all or
 * nothing). Mixing translation units that do and don't define it is an
 * ODR violation: the linker silently keeps only one of the two differing
 * bodies and uses it for every TU, so a fault-injection-instrumented TU
 * can end up silently running the *other* TU's non-instrumented code
 * instead of failing to build. Keep any fault-injection-enabled
 * translation unit in its own, separate binary from ordinary
 * (non-instrumented) ones -- see `tests/test_ipc_ring_fault_injection.cpp`'s
 * own dedicated CMake target for a worked example. (By contrast, the
 * plain C API in `reloco_ipc_ring.h` is `static inline`, hence internal
 * linkage per TU, and is safe to mix.)
 */
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <type_traits>
#include <utility>

// Pulled in here, before the code below, so reloco_ipc_ring.h's own
// conditional `#include "fault_injection.hpp"` becomes a no-op
// `#pragma once` re-hit.
//
// IMPORTANT (ODR): RELOCO_ENABLE_FAULT_INJECTION changes the *body* of
// ipc_producer::write_slices()/ipc_consumer::read_slices() below (adding
// the fault-point calls); as implicitly-inline member functions they
// have external/vague linkage, so every translation unit in the same
// program that includes this header must define
// RELOCO_ENABLE_FAULT_INJECTION identically (all or nothing) -- mixing
// TUs that do and don't define it is a One Definition Rule violation:
// the linker keeps only one of the two differing bodies and silently
// uses it for every TU, so a fault-injection-instrumented TU can end up
// silently running the *other* TU's non-instrumented code instead of
// failing to build. Keep any fault-injection-enabled translation unit
// in its own, separate binary from ordinary (non-instrumented) ones
// (see tests/test_ipc_ring_fault_injection.cpp's own dedicated CMake
// target for a worked example).
#if defined(RELOCO_ENABLE_FAULT_INJECTION)
#include <reloco/fault_injection.hpp>
#endif

// reloco_ipc_ring.h defaults RELOCO_IPC_ASSERT to plain libc assert()
// for userspace/bare-metal builds (see that header's own comment). Since
// this wrapper already depends on error.hpp/expected.hpp -- which pulls
// in detail/assert.hpp -- route the C header's own overflow-verification
// asserts (in reloco_ipc_try_write()/reloco_ipc_try_read()) through the
// same RELOCO_ASSERT machinery this wrapper uses for its own equivalent
// checks in write_slices()/read_slices(), for one consistent
// failure-reporting/handler story across both files. Must be defined
// before reloco_ipc_ring.h is first included (below).
#ifndef RELOCO_IPC_ASSERT
#define RELOCO_IPC_ASSERT(cond) RELOCO_ASSERT(cond, "reloco_ipc_ring: invariant violated")
#endif

#include "reloco_ipc_ring.h"

// Moves the own index on. This wrapper is C++-only (userspace), unlike reloco_ipc_ring.h which also supports plain C
// and kernel builds, so it can use a single atomic read-modify-write: that line is *the* linearization point for this
// side of the SPSC handoff. With a port there may be no such instruction, and the index has one writer: loading and
// storing it is enough.
#ifdef RELOCO_IPC_PORT_CUSTOM
#define RELOCO_IPC_FETCH_ADD_RELEASE(ptr, val) RELOCO_IPC_STORE_RELEASE((ptr), RELOCO_IPC_LOAD_RELAXED(ptr) + (val))
#else
#define RELOCO_IPC_FETCH_ADD_RELEASE(ptr, val) __atomic_fetch_add((ptr), (val), __ATOMIC_RELEASE)
#endif

namespace reloco {

namespace detail {
// Whether @p mapping can hold a page with @p capacity payload bytes: big enough, and aligned like the page.
inline bool ipc_mapping_fits(span<uint8_t> mapping, uint32_t capacity) noexcept {
  constexpr std::size_t header = offsetof(reloco_ipc_spsc_page, payload);
  if (mapping.size() < header || mapping.size() - header < capacity) {
    return false;
  }
  std::uintptr_t at = 0;
  RELOCO_UNSAFE("reads the address only, to check its alignment") {
    at = reinterpret_cast<std::uintptr_t>(mapping.data());
  }
  return at % alignof(reloco_ipc_spsc_page) == 0;
}
} // namespace detail

// =========================================================================
// IPC PRODUCER (Writer Domain)
// =========================================================================

/** @brief C++ producer interface for the IPC single-producer ring. */
class RELOCO_POINTER ipc_producer {
  reloco_ipc_producer ctx_{};

  constexpr ipc_producer() noexcept = default;

public:
  using size_type = uint32_t;

  /**
   * @brief Mounts the shared memory page @p mapping for writing; the producer borrows it.
   * @param mapping The whole mapping: the page header followed by @p expected_capacity_bytes of payload, aligned
   * like `reloco_ipc_spsc_page`.
   * @return The mounted producer; `invalid_argument` when the mapping is too small or misaligned, or its header
   * does not match (ABI or tampering).
   */
  [[nodiscard]] static result<ipc_producer> create(span<uint8_t> mapping RELOCO_LIFETIMEBOUND,
                                                   uint32_t expected_capacity_bytes) noexcept {
    if (!detail::ipc_mapping_fits(mapping, expected_capacity_bytes)) {
      return reloco::unexpected(error::invalid_argument);
    }
    RELOCO_UNSAFE("the mapping was checked to hold an aligned page header and its payload, and the result borrows it") {
      return unsafe_create(mapping.data(), expected_capacity_bytes);
    }
  }

  /**
   * @brief Mounts the page at @p mapped_page for writing (Rust's `from_raw`).
   * @param mapped_page The shared memory region: an aligned page header followed by @p expected_capacity_bytes of
   * payload, mapped for as long as the producer is used.
   */
  RELOCO_UNSAFE("mapped_page must hold the page and its payload while the producer lives")
  [[nodiscard]] static result<ipc_producer> unsafe_create(void *mapped_page RELOCO_LIFETIMEBOUND,
                                                          uint32_t expected_capacity_bytes) noexcept {
    RELOCO_UNSAFE("mapped_page must hold the page and its payload while the producer lives") {
      ipc_producer p;
      if (reloco_ipc_producer_init(&p.ctx_, static_cast<reloco_ipc_spsc_page *>(mapped_page),
                                   expected_capacity_bytes) != 0) {
        return reloco::unexpected(error::invalid_argument);
      }
      return p;
    }
  }

  /** @brief The index of the next byte that is written: how many were since the page was made, if it began with 0. */
  [[nodiscard]] uint64_t index() const noexcept { return RELOCO_IPC_LOAD_RELAXED(&page().write_idx); }

  // Disable Copy
  ipc_producer(const ipc_producer &) = delete;
  ipc_producer &operator=(const ipc_producer &) = delete;

  // Enable Move (Required to return via reloco::result)
  ipc_producer(ipc_producer &&) noexcept = default;
  ipc_producer &operator=(ipc_producer &&) noexcept = default;

  // ---- Basic API ----

  /**
   * @brief Attempts an all-or-nothing write of `data.size()` bytes.
   * @return `Ok` holding the number of bytes written -- `data.size()` on
   * success, or `0` if there is not currently enough free space (benign,
   * retryable). `Err(error::security_violation)` if the consumer's
   * index was found to be spoofed/corrupted -- the ring is compromised
   * and must not be used again.
   */
  [[nodiscard]] result<size_type> try_write(span<const uint8_t> data) & noexcept {
    const auto len = checked_cast<uint32_t>(data.size());
    if (!len) {
      return reloco::unexpected(error::invalid_argument); // larger than any ring can hold
    }
    reloco_ipc_ssize_t rc = 0;
    RELOCO_UNSAFE("ctx_ was mounted on a page that outlives this; data holds len bytes") {
      rc = reloco_ipc_try_write(&ctx_, data.data(), *len);
    }
    const auto written = checked_cast<size_type>(rc);
    if (rc < 0 || !written) {
      return reloco::unexpected(error::security_violation);
    }
    return *written;
  }

  // ---- RAII Zero-Copy Write Transaction ----

  /** @brief RAII zero-copy transaction for writing one IPC message. */
  class RELOCO_POINTER write_tx {
    reloco::optional<ipc_producer &> p_;
    std::pair<span<uint8_t>, span<uint8_t>> spans_;

    friend class ipc_producer;
    write_tx(ipc_producer &p RELOCO_LIFETIMEBOUND,
             std::pair<span<uint8_t>, span<uint8_t>> spans RELOCO_LIFETIMEBOUND) noexcept

        : p_(p), spans_(spans) {}

  public:
    write_tx(const write_tx &) = delete;
    write_tx &operator=(const write_tx &) = delete;
    write_tx(write_tx &&other) noexcept : p_(std::exchange(other.p_, reloco::nullopt)), spans_(other.spans_) {}

    [[nodiscard]] constexpr explicit operator bool() const noexcept { return p_.has_value() && !spans_.first.empty(); }

    [[nodiscard]] span<uint8_t> chunk1() const noexcept RELOCO_LIFETIMEBOUND { return spans_.first; }
    [[nodiscard]] span<uint8_t> chunk2() const noexcept RELOCO_LIFETIMEBOUND { return spans_.second; }

    /** @brief Publishes the first @p bytes of both chunks together: no more than they have. */
    void commit(size_type bytes) && noexcept {
      RELOCO_ASSERT(bytes <= spans_.first.size() + spans_.second.size(), "reloco_ipc_ring: commits more than it has");
      if (const reloco::optional<ipc_producer &> p = std::exchange(p_, reloco::nullopt)) {
        p->commit(bytes);
      }
    }
  };

  [[nodiscard]] result<write_tx> begin_write(size_type min_bytes = 1) & noexcept RELOCO_LIFETIMEBOUND {
    auto slices = write_slices(min_bytes);
    if (!slices) {
      return reloco::unexpected(slices.error());
    }
    return write_tx(*this, *slices);
  }

private:
  /**
   * @brief Computes the up-to-two contiguous spans currently available
   * to write (bounded by `cap`, not clamped to `min_bytes`).
   * @return `Ok` holding the (possibly empty, if there is not currently
   * enough free space -- benign) span pair. `Err(error::security_violation)`
   * if the consumer's index was found to be spoofed/corrupted.
   */
  [[nodiscard]] result<std::pair<span<uint8_t>, span<uint8_t>>>
  write_slices(size_type min_bytes) & noexcept RELOCO_LIFETIMEBOUND {
    reloco_ipc_spsc_page &page = this->page();
    const uint64_t w = RELOCO_IPC_LOAD_RELAXED(&page.write_idx);
    uint64_t r = ctx_.cached_read_idx;
    const uint32_t cap = ctx_.capacity;
    uint64_t in_use = w - r;

    if (in_use >= cap || cap - in_use < min_bytes) {
      RELOCO_IPC_LOAD_ACQUIRE_FAULT(&page.read_idx, producer_read_idx_refresh, r);
      ctx_.cached_read_idx = r;
      in_use = w - r;
    }

    // IPC SECURITY BOUNDARY: Detect malicious consumer index spoofing.
    if (in_use > cap) {
      return reloco::unexpected(error::security_violation);
    }

    if (cap - in_use < min_bytes) {
      return std::pair<span<uint8_t>, span<uint8_t>>{}; // Benign: not enough free space yet.
    }

    // Formally verified (see `reloco_ipc_available_from_in_use()`/
    // `reloco_ipc_offset_in_page()`/`reloco_ipc_first_chunk_len()` in
    // reloco_ipc_ring.h, and proofs/README.md): `in_use <= cap` was just
    // checked, so the narrowing to uint32_t is lossless, and
    // `physical_w` is strictly less than the validated power-of-two
    // `cap`, so `cap - physical_w` cannot underflow.
    const uint32_t available = reloco_ipc_available_from_in_use(in_use, cap);
    const uint32_t physical_w = reloco_ipc_offset_in_page(w, cap);
    const uint32_t first_chunk = reloco_ipc_first_chunk_len(physical_w, cap, available);

    const span<uint8_t> payload = this->payload();
    const span<uint8_t> s1 = payload.subspan(physical_w, first_chunk);
    span<uint8_t> s2;
    if (first_chunk < available) {
      s2 = payload.first(available - first_chunk);
    }
    return std::pair<span<uint8_t>, span<uint8_t>>{s1, s2};
  }

  void commit(size_type bytes) & noexcept {
    reloco_ipc_spsc_page &page = this->page();
#ifdef RELOCO_IPC_PORT_CUSTOM
    RELOCO_UNSAFE("the page is mounted, and the transaction had at least so many bytes") {
      reloco_ipc_after_payload_write(&page, RELOCO_IPC_LOAD_RELAXED(&page.write_idx), ctx_.capacity, bytes);
    }
#endif
    RELOCO_IPC_FETCH_ADD_RELEASE(&page.write_idx, bytes);
  }

  // The mounted page: create() checked it, and the producer borrows its mapping.
  [[nodiscard]] reloco_ipc_spsc_page &page() const noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("ctx_.page is the page mounted by create, whose mapping outlives this") { return *ctx_.page; }
  }
  // The page's payload: capacity bytes after the header (create checked the mapping holds them).
  [[nodiscard]] span<uint8_t> payload() const noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("the mapping holds capacity payload bytes after the header (checked by create)") {
      return span<uint8_t>(ctx_.page->payload, ctx_.capacity);
    }
  }
};

// =========================================================================
// IPC CONSUMER (Reader Domain)
// =========================================================================

/** @brief C++ consumer interface for the IPC single-consumer ring. */
class RELOCO_POINTER ipc_consumer {
  reloco_ipc_consumer ctx_{};

  // Private constructor
  ipc_consumer() noexcept = default;

public:
  using size_type = uint32_t;

  /** @brief Mounts the shared memory page @p mapping for reading; see `ipc_producer::create`. */
  [[nodiscard]] static result<ipc_consumer> create(span<uint8_t> mapping RELOCO_LIFETIMEBOUND,
                                                   uint32_t expected_capacity_bytes) noexcept {
    if (!detail::ipc_mapping_fits(mapping, expected_capacity_bytes)) {
      return reloco::unexpected(error::invalid_argument);
    }
    RELOCO_UNSAFE("the mapping was checked to hold an aligned page header and its payload, and the result borrows it") {
      return unsafe_create(mapping.data(), expected_capacity_bytes);
    }
  }

  /** @brief Mounts the page at @p mapped_page for reading (Rust's `from_raw`); see `ipc_producer::unsafe_create`. */
  RELOCO_UNSAFE("mapped_page must hold the page and its payload while the consumer lives")
  [[nodiscard]] static result<ipc_consumer> unsafe_create(void *mapped_page RELOCO_LIFETIMEBOUND,
                                                          uint32_t expected_capacity_bytes) noexcept {
    RELOCO_UNSAFE("mapped_page must hold the page and its payload while the consumer lives") {
      ipc_consumer c;
      if (reloco_ipc_consumer_init(&c.ctx_, static_cast<reloco_ipc_spsc_page *>(mapped_page),
                                   expected_capacity_bytes) != 0) {
        return reloco::unexpected(error::invalid_argument);
      }
      return c;
    }
  }

  /**
   * @brief Mounts the page for reading from the index @p start on, as after a crash; what is before it counts as read.
   * It cannot go back before the page's `read_idx`; see `reloco_ipc_consumer_init_at`.
   * @return `invalid_argument` as from `create`, or if @p start is not within what there is to read;
   * `security_violation` if the indexes of the page cannot be true.
   */
  [[nodiscard]] static result<ipc_consumer> create_at(span<uint8_t> mapping RELOCO_LIFETIMEBOUND,
                                                      uint32_t expected_capacity_bytes, uint64_t start) noexcept {
    if (!detail::ipc_mapping_fits(mapping, expected_capacity_bytes)) {
      return reloco::unexpected(error::invalid_argument);
    }
    RELOCO_UNSAFE("the mapping was checked to hold an aligned page header and its payload, and the result borrows it") {
      return unsafe_create_at(mapping.data(), expected_capacity_bytes, start);
    }
  }

  /** @brief `create_at` for the page at @p mapped_page; see `ipc_producer::unsafe_create`. */
  RELOCO_UNSAFE("mapped_page must hold the page and its payload while the consumer lives")
  [[nodiscard]] static result<ipc_consumer>
  unsafe_create_at(void *mapped_page RELOCO_LIFETIMEBOUND, uint32_t expected_capacity_bytes, uint64_t start) noexcept {
    RELOCO_UNSAFE("mapped_page must hold the page and its payload while the consumer lives") {
      ipc_consumer c;
      const int rc = reloco_ipc_consumer_init_at(&c.ctx_, static_cast<reloco_ipc_spsc_page *>(mapped_page),
                                                 expected_capacity_bytes, start);
      if (rc != 0) {
        return reloco::unexpected(rc == -1 ? error::invalid_argument : error::security_violation);
      }
      return c;
    }
  }

  /** @brief The index of the next byte that is read. */
  [[nodiscard]] uint64_t index() const noexcept { return RELOCO_IPC_LOAD_RELAXED(&page().read_idx); }

  // Disable Copy
  ipc_consumer(const ipc_consumer &) = delete;
  ipc_consumer &operator=(const ipc_consumer &) = delete;

  // Enable Move
  ipc_consumer(ipc_consumer &&) noexcept = default;
  ipc_consumer &operator=(ipc_consumer &&) noexcept = default;

  // ---- Basic API ----

  /**
   * @brief Attempts an all-or-nothing read of `dest.size()` bytes.
   * @return `Ok` holding the number of bytes read -- `dest.size()` on
   * success, or `0` if there is not currently enough data (benign,
   * retryable). `Err(error::security_violation)` if the producer's
   * index was found to be spoofed/corrupted -- the ring is compromised
   * and must not be used again.
   */
  [[nodiscard]] result<size_type> try_read(span<uint8_t> dest) & noexcept {
    const auto len = checked_cast<uint32_t>(dest.size());
    if (!len) {
      return reloco::unexpected(error::invalid_argument); // larger than any ring can hold
    }
    reloco_ipc_ssize_t rc = 0;
    RELOCO_UNSAFE("ctx_ was mounted on a page that outlives this; dest holds len bytes") {
      rc = reloco_ipc_try_read(&ctx_, dest.data(), *len);
    }
    const auto read = checked_cast<size_type>(rc);
    if (rc < 0 || !read) {
      return reloco::unexpected(error::security_violation);
    }
    return *read;
  }

  // ---- RAII Zero-Copy Read Transaction ----

  /** @brief RAII zero-copy transaction for reading one IPC message. */
  class RELOCO_POINTER read_tx {
    reloco::optional<ipc_consumer &> c_;
    std::pair<span<const uint8_t>, span<const uint8_t>> spans_;

    friend class ipc_consumer;
    read_tx(ipc_consumer &c RELOCO_LIFETIMEBOUND,
            std::pair<span<const uint8_t>, span<const uint8_t>> spans RELOCO_LIFETIMEBOUND) noexcept

        : c_(c), spans_(spans) {}

  public:
    read_tx(const read_tx &) = delete;
    read_tx &operator=(const read_tx &) = delete;
    read_tx(read_tx &&other) noexcept : c_(std::exchange(other.c_, reloco::nullopt)), spans_(other.spans_) {}

    [[nodiscard]] constexpr explicit operator bool() const noexcept { return c_.has_value() && !spans_.first.empty(); }

    [[nodiscard]] span<const uint8_t> chunk1() const noexcept RELOCO_LIFETIMEBOUND { return spans_.first; }
    [[nodiscard]] span<const uint8_t> chunk2() const noexcept RELOCO_LIFETIMEBOUND { return spans_.second; }

    /** @brief Gives the first @p bytes of both chunks together back to the producer: no more than they have. */
    void consume(size_type bytes) && noexcept {
      RELOCO_ASSERT(bytes <= spans_.first.size() + spans_.second.size(), "reloco_ipc_ring: consumes more than it has");
      if (const reloco::optional<ipc_consumer &> c = std::exchange(c_, reloco::nullopt)) {
        c->consume(bytes);
      }
    }
  };

  [[nodiscard]] result<read_tx> begin_read(size_type min_bytes = 1) & noexcept RELOCO_LIFETIMEBOUND {
    auto slices = read_slices(min_bytes);
    if (!slices) {
      return reloco::unexpected(slices.error());
    }
    return read_tx(*this, *slices);
  }

private:
  /**
   * @brief Computes the up-to-two contiguous spans currently available
   * to read (bounded by `cap`, not clamped to `min_bytes`).
   * @return `Ok` holding the (possibly empty, if there is not currently
   * enough data -- benign) span pair. `Err(error::security_violation)`
   * if the producer's index was found to be spoofed/corrupted.
   */
  [[nodiscard]] result<std::pair<span<const uint8_t>, span<const uint8_t>>>
  read_slices(size_type min_bytes) & noexcept RELOCO_LIFETIMEBOUND {
    reloco_ipc_spsc_page &page = this->page();
    const uint64_t r = RELOCO_IPC_LOAD_RELAXED(&page.read_idx);
    uint64_t w = ctx_.cached_write_idx;
    const uint32_t cap = ctx_.capacity;
    uint64_t available = w - r;

    if (available < min_bytes) {
      RELOCO_IPC_LOAD_ACQUIRE_FAULT(&page.write_idx, consumer_write_idx_refresh, w);
      ctx_.cached_write_idx = w;
      available = w - r;
    }

    // IPC SECURITY BOUNDARY: Detect malicious producer index spoofing.
    if (available > cap) {
      return reloco::unexpected(error::security_violation);
    }

    if (available < min_bytes) {
      return std::pair<span<const uint8_t>, span<const uint8_t>>{}; // Benign: not enough data yet.
    }

    // Formally verified (see `reloco_ipc_offset_in_page()`/
    // `reloco_ipc_first_chunk_len()` in reloco_ipc_ring.h, and
    // proofs/README.md): `available <= cap` (checked above) fits
    // losslessly in uint32_t; `physical_r` is strictly less than the
    // validated power-of-two `cap`, so `cap - physical_r` cannot
    // underflow.
    RELOCO_ASSERT(available <= cap, "reloco_ipc_ring: available must not exceed capacity");
    const auto available_checked = checked_cast<uint32_t>(available);
    if (!available_checked) {
      return reloco::unexpected(error::security_violation);
    }
    const uint32_t available32 = *available_checked;
    const uint32_t physical_r = reloco_ipc_offset_in_page(r, cap);
    const uint32_t first_chunk = reloco_ipc_first_chunk_len(physical_r, cap, available32);

#ifdef RELOCO_IPC_PORT_CUSTOM
    RELOCO_UNSAFE("the page is mounted, and available32 <= cap") {
      reloco_ipc_before_payload_read(&page, r, cap, available32);
    }
#endif
    const span<const uint8_t> payload = this->payload();
    const span<const uint8_t> s1 = payload.subspan(physical_r, first_chunk);
    span<const uint8_t> s2;
    if (first_chunk < available32) {
      s2 = payload.first(available32 - first_chunk);
    }
    return std::pair<span<const uint8_t>, span<const uint8_t>>{s1, s2};
  }

  void consume(size_type bytes) & noexcept { RELOCO_IPC_FETCH_ADD_RELEASE(&page().read_idx, bytes); }

  // The mounted page: create() checked it, and the consumer borrows its mapping.
  [[nodiscard]] reloco_ipc_spsc_page &page() const noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("ctx_.page is the page mounted by create, whose mapping outlives this") { return *ctx_.page; }
  }
  // The page's payload: capacity bytes after the header (create checked the mapping holds them).
  [[nodiscard]] span<const uint8_t> payload() const noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("the mapping holds capacity payload bytes after the header (checked by create)") {
      return span<const uint8_t>(ctx_.page->payload, ctx_.capacity);
    }
  }
};

// =========================================================================
// BOTH HALVES IN ONE PROCESS
// =========================================================================

/** @brief The two halves of one ring, mounted by @ref ipc_split; both borrow its mapping. */
struct RELOCO_POINTER ipc_ring_halves {
  ipc_producer producer;
  ipc_consumer consumer;
};

/**
 * @brief Mounts both halves of the ring on one mapping (Rust's ringbuf `split()`, `mpsc::channel()`): the producer
 * first, then the consumer, which checks the header the producer accepted.
 *
 * One borrow of the mapping covers both halves. Mounting each with its own `create()` would take the mapping
 * exclusively twice; across processes each side maps the page itself and calls its own `create()`.
 * @return The halves; `invalid_argument` as `ipc_producer::create` and `ipc_consumer::create` report it.
 */
[[nodiscard]] inline result<ipc_ring_halves> ipc_split(span<uint8_t> mapping RELOCO_LIFETIMEBOUND,
                                                       uint32_t expected_capacity_bytes) noexcept {
  auto producer = ipc_producer::create(mapping, expected_capacity_bytes);
  if (!producer) {
    return reloco::unexpected(producer.error());
  }
  RELOCO_UNSAFE("producer and consumer change disjoint parts of the page, as SPSC requires: each its own index, the "
                "producer the free payload and the consumer the published payload; create checked the mapping, and "
                "the result borrows it") {
    auto consumer = ipc_consumer::unsafe_create(mapping.data(), expected_capacity_bytes);
    if (!consumer) {
      return reloco::unexpected(consumer.error());
    }
    return ipc_ring_halves{std::move(*producer), std::move(*consumer)};
  }
}

} // namespace reloco
