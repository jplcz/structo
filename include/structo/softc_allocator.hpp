// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file softc_allocator.hpp
 * @brief `structo::softc_allocator<Lock, BlockSizes...>`: a caching, size-class `reloco::allocator_ref` backend for
 * objects that are allocated and freed over and over with the same few sizes (the FreeBSD newbus/kobj softc
 * pattern: `malloc(M_ZERO)` on attach, `free` on detach, thousands of times for the same device types).
 *
 * Design:
 * - **Compile-time size classes.** `BlockSizes...` (strictly ascending, each `>= sizeof(void*)`) are the only block
 *   sizes ever handed out. A request is rounded up to the smallest class that fits (`allocate()` reports the class
 *   size as `mem_block::size`), so several nearby sizes share one cache list. The caller chooses the classes, so
 *   the rounding waste is a deliberate, visible trade-off (e.g. `sizeof(uart_softc)`, `sizeof(mmc_softc)`).
 * - **No slabs, small per-block header.** Every block is an individual upstream allocation of
 *   `class size + offset` bytes. The `offset` bytes in front of the pointer handed to the caller hold a small
 *   header (`{offset, class index}`, 16 bytes on 64-bit targets) padded up to `alignment`. The header makes
 *   `deallocate()` independent of the caller's size (class and upstream footprint are read back from it) and is what
 *   lets over-aligned blocks be recognised and freed to upstream. A freed normal block is not returned to the upstream allocator: it is pushed onto its
 *   class's intrusive singly-linked free list (the link lives in the first word of the free block's user area, so
 *   there is no extra allocation). The next `allocate()` of that class pops it with no upstream call.
 * - **Alignment.** Requests up to `options.alignment` (default `alignof(std::max_align_t)`) use normal, cacheable
 *   blocks. Over-aligned requests are rare, so they are never cached: they get a block of `class size + A` bytes
 *   from upstream (aligned to `A`, header offset `A`) and `deallocate()` hands it straight back to upstream.
 * - **Borrowing.** With `options.borrow_percent = P > 0`, an empty class may take a cached block from a larger class
 *   whose size is at most `P`% bigger (e.g. 25: a 128-byte request may get a 160-byte block). `mem_block::size`
 *   reports the real block size and the block returns to its own class on free. Borrowing is never used for
 *   over-aligned requests.
 * - **Larger requests defer to upstream.** A request bigger than the largest class goes straight to the upstream
 *   `allocator_ref` with the requested alignment, has no header and is never cached.
 * - **Sizes.** `deallocate(ptr, bytes)` uses `bytes` only to tell class blocks (`bytes <=` largest class) from
 *   oversized ones, so pass a value in `[requested, mem_block::size]`, exactly like `reloco::bucket_allocator`.
 * - **Trimming.** Cached blocks are memory the system cannot use. `trim(keep_bytes)` hands cached blocks back to
 *   the upstream allocator, largest class first, until at most `keep_bytes` remain cached. An optional hard cap
 *   (`softc_allocator_options::max_cached_bytes`, changeable with `set_max_cached_bytes`) makes `deallocate()`
 *   release a block to upstream instead of caching it whenever the cache would exceed the cap. The destructor trims
 *   everything; blocks still *allocated* at that point stay the caller's.
 * - **Locking.** One `Lock` (`null_mutex` or `reloco::spin_lock`/`reloco::mutex`, anything with `lock()`/`unlock()`)
 *   protects the whole allocator. The upstream allocator (which may block or sleep) is never called while the lock
 *   is held.
 * - **Zeroing.** `softc_allocator_options::zero_on_allocate` zeroes every block handed out from a size class
 *   (cached blocks are dirty), matching `malloc(M_ZERO)`; newbus expects zeroed softc memory.
 *
 * Like every reloco backend it is neither copyable nor movable and exposes itself only through `.ref()`.
 *
 * Rules (full list also in docs/softc_allocator.md):
 * 1. `BlockSizes...` strictly ascending and `>= sizeof(void*)`, checked by `static_assert`.
 * 2. `options.alignment` is a power of two; it is raised to the header's own alignment if smaller.
 * 3. Pass `deallocate()` a size in `[requested, mem_block::size]`.
 * 4. The upstream allocator must outlive the softc allocator and must accept `deallocate(ptr, size)` with the exact
 *    size it handed out (`class size + offset` for class blocks, the request size for oversized ones).
 * 5. `expand_in_place` succeeds without copying while the new size still fits the block's class.
 *
 * @code
 * // The `Lock` policy is anything with lock()/unlock(): reloco::null_mutex (single owner), reloco::spin_lock, ...
 * // Classes are the sizes of the softcs this subsystem allocates, in ascending order.
 * struct uart_softc { char data[200]; };
 * struct mmc_softc { char data[1000]; };
 *
 * structo::softc_allocator<reloco::spin_lock, sizeof(uart_softc), sizeof(mmc_softc), 4096> softcs(
 *     reloco::default_allocator());                                 // upstream (e.g. the kernel malloc wrapper)
 *
 * structo::softc_allocator_options opts;
 * opts.alignment = 16;                                              // alignment of normal blocks
 * opts.max_cached_bytes = 256 * 1024;                               // never cache more than 256 KiB
 * opts.zero_on_allocate = true;                                     // M_ZERO behaviour
 * structo::softc_allocator<reloco::spin_lock, sizeof(uart_softc), sizeof(mmc_softc), 4096> softcs2(
 *     reloco::default_allocator(), opts);
 *
 * reloco::allocator_ref ref = softcs2.ref();                        // drop-in replacement for any allocator_ref
 * auto blk = ref.allocate(sizeof(uart_softc), 16);                  // first call: upstream; later: from the cache
 * // ... use blk->ptr ...
 * ref.deallocate(blk->ptr, blk->size);                              // goes onto the uart_softc-class free list
 * auto dma = ref.allocate(sizeof(mmc_softc), 64);                   // over-aligned (64 > 16) is fine too
 * ref.deallocate(dma->ptr, dma->size);
 * softcs2.trim(64 * 1024);                                          // under memory pressure: keep <= 64 KiB cached
 * @endcode
 */

#include <reloco/allocator.hpp>
#include <reloco/array.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/detail/sanitizer.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/pool_allocator.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>

RELOCO_BEGIN_UNSAFE_BUFFER_USAGE

// Unsafe by design: blocks carry an in-band header and free blocks are threaded onto intrusive lists through their
// own memory. Exempt from reloco-tidy memory-safety rules; callers see the typed, checked API.
RELOCO_BEGIN_UNSAFE_CODE

namespace structo {

/** @brief Runtime options of `softc_allocator`. */
struct RELOCO_COPYABLE softc_allocator_options {
  std::size_t alignment = alignof(std::max_align_t); ///< Alignment of normal blocks (power of two).
  std::size_t max_cached_bytes = ~std::size_t{0};    ///< Hard cap on upstream bytes kept in the free lists.
  bool zero_on_allocate = false;                     ///< Zero every block handed out from a size class.
  /// A miss in class i may take a cached block from a larger class j when `size[j] <= size[i] * (100 + pct) / 100`.
  /// 0 (default) disables borrowing.
  std::size_t borrow_percent = 0;
};

/** @brief Snapshot of the allocator's bookkeeping, see `softc_allocator::stats()`. */
struct RELOCO_COPYABLE softc_allocator_stats {
  std::size_t cached_bytes = 0;           ///< Upstream bytes (blocks plus headers) sitting in the free lists.
  std::size_t cached_blocks = 0;          ///< Blocks sitting in the free lists.
  std::uint64_t cache_hits = 0;           ///< Allocations satisfied from a free list.
  std::uint64_t cache_misses = 0;         ///< Class allocations that had to go to upstream.
  std::uint64_t borrowed = 0;             ///< Cache hits served by a larger class (subset of cache_hits).
  std::uint64_t returned_to_upstream = 0; ///< Blocks handed back to upstream by trim()/cap (not oversized ones).
};

/** @brief Owning state of `softc_allocator`: per-class free lists, upstream, limits and counters. */
template <typename Lock, std::size_t... BlockSizes> class RELOCO_OWNER softc_allocator_context {
  static constexpr std::size_t bucket_count = sizeof...(BlockSizes);
  static_assert(bucket_count >= 1, "softc_allocator: at least one block size is required");

  static constexpr reloco::array<std::size_t, bucket_count> bucket_sizes = {BlockSizes...};

  [[nodiscard]] static constexpr bool sizes_valid() noexcept {
    for (std::size_t i = 0; i < bucket_count; ++i) {
      if (bucket_sizes[i] < sizeof(void *))
        return false;
      if (i > 0 && bucket_sizes[i] <= bucket_sizes[i - 1])
        return false;
    }
    return true;
  }

  static_assert(sizes_valid(), "softc_allocator: BlockSizes... must be strictly ascending and >= sizeof(void*)");

  // In-band header stored immediately before the pointer handed to the caller.
  struct block_header {
    std::size_t offset; // bytes between the upstream pointer and the user pointer (== alignment of the block)
    std::size_t cls;    // size class index
  };

public:
  /** @param upstream Allocator that supplies and receives every block. Must outlive this context. */
  constexpr explicit softc_allocator_context(reloco::allocator_ref upstream,
                                             const softc_allocator_options &options = {}) noexcept
      : upstream_(upstream), alignment_(normalize_alignment(options.alignment)),
        offset_(round_up(sizeof(block_header), alignment_)), max_cached_bytes_(options.max_cached_bytes),
        borrow_percent_(options.borrow_percent), zero_(options.zero_on_allocate) {
    RELOCO_ASSERT(options.alignment != 0 && (options.alignment & (options.alignment - 1)) == 0,
                  "softc_allocator: alignment must be a power of two");
  }

  softc_allocator_context(const softc_allocator_context &) = delete;
  softc_allocator_context &operator=(const softc_allocator_context &) = delete;
  softc_allocator_context(softc_allocator_context &&) = delete;
  softc_allocator_context &operator=(softc_allocator_context &&) = delete;

  ~softc_allocator_context() noexcept { (void)trim(0); }

  [[nodiscard]] reloco::result<reloco::mem_block> try_allocate_block(std::size_t bytes,
                                                                    std::size_t alignment) noexcept {
    const std::size_t idx = find_bucket(bytes);
    if (idx == bucket_count)
      return upstream_.allocate(bytes, alignment);

    const bool over = alignment > alignment_;
    std::size_t cls = idx;
    void *ptr = nullptr;
    if (!over) {
      // Over-aligned blocks are rare and never cached, so only normal blocks look at the free lists.
      lock_.lock();
      ptr = pop_normal(cls);
      for (std::size_t j = idx + 1; ptr == nullptr && j < bucket_count && fits_borrow(idx, j); ++j) {
        ptr = pop_normal(j);
        if (ptr != nullptr) {
          cls = j;
          ++borrowed_;
        }
      }
      if (ptr != nullptr)
        ++hits_;
      else
        ++misses_;
      lock_.unlock();
    }
    const std::size_t size = bucket_sizes[cls];

    if (ptr == nullptr) {
      // Never hold lock_ across the upstream call: it may block or sleep.
      const std::size_t offset = over ? alignment : offset_;
      auto fresh = upstream_.allocate(size + offset, over ? alignment : alignment_);
      if (!fresh)
        return reloco::unexpected(fresh.error());
      ptr = static_cast<std::byte *>(fresh->ptr) + offset;
      *header_of(ptr) = block_header{offset, cls};
    }
    if (zero_)
      std::memset(ptr, 0, size);
    return reloco::mem_block{ptr, size};
  }

  void deallocate_block(void *ptr, std::size_t bytes) noexcept {
    if (find_bucket(bytes) == bucket_count) {
      upstream_.deallocate(ptr, bytes);
      return;
    }
    const block_header hdr = *header_of(ptr);
    const std::size_t footprint = bucket_sizes[hdr.cls] + hdr.offset;

    lock_.lock();
    // Over-aligned blocks (offset != offset_) are never cached.
    const bool keep = hdr.offset == offset_ && cached_bytes_ <= max_cached_bytes_ &&
                      footprint <= max_cached_bytes_ - cached_bytes_;
    if (keep) {
      *static_cast<void **>(ptr) = heads_[hdr.cls];
      heads_[hdr.cls] = ptr;
      cached_bytes_ += footprint;
      ++cached_blocks_;
    } else {
      ++returned_;
    }
    lock_.unlock();

    if (!keep)
      upstream_.deallocate(static_cast<std::byte *>(ptr) - hdr.offset, footprint);
  }

  [[nodiscard]] reloco::result<std::size_t> try_expand_in_place(void *ptr, std::size_t old_size,
                                                                std::size_t new_size) noexcept {
    const std::size_t idx = find_bucket(old_size);
    if (idx == bucket_count) {
      if (!upstream_.can_expand_in_place())
        return reloco::unexpected(reloco::error::allocation_failed);
      return upstream_.expand_in_place(ptr, old_size, new_size);
    }
#if !RELOCO_ASAN_ENABLED
    // The block's real class comes from its header (a borrowed block is larger than find_bucket(old_size) suggests),
    // so growing within it needs no copy. Compiled out under AddressSanitizer so instrumented runs keep
    // exercising the real allocate/copy/free path.
    if (new_size <= bucket_sizes[header_of(ptr)->cls])
      return new_size;
#endif
    return reloco::unexpected(reloco::error::allocation_failed);
  }

  [[nodiscard]] reloco::result<reloco::mem_block> try_reallocate_block(void *ptr, std::size_t old_size,
                                                                       std::size_t new_size,
                                                                       std::size_t alignment) noexcept {
    if (find_bucket(old_size) == bucket_count) {
      if (!upstream_.can_reallocate())
        return reloco::unexpected(reloco::error::allocation_failed);
      return upstream_.reallocate(ptr, old_size, new_size, alignment);
    }
    auto grown = try_allocate_block(new_size, alignment);
    if (!grown)
      return grown;
    std::memcpy(grown->ptr, ptr, old_size < new_size ? old_size : new_size);
    deallocate_block(ptr, old_size);
    return grown;
  }

  /** @brief Returns cached blocks to upstream, largest class first, until at most @p keep_bytes stay cached.
   * @return Upstream bytes handed back. Blocks that are currently allocated are never touched. */
  std::size_t trim(std::size_t keep_bytes = 0) noexcept {
    std::size_t released = 0;
    for (;;) {
      void *ptr = nullptr;
      std::size_t footprint = 0;
      std::size_t offset = 0;
      lock_.lock();
      if (cached_bytes_ > keep_bytes) {
        for (std::size_t i = bucket_count; i-- > 0 && ptr == nullptr;) {
          if (heads_[i] == nullptr)
            continue;
          ptr = heads_[i];
          heads_[i] = *static_cast<void **>(ptr);
          offset = offset_;
          footprint = bucket_sizes[i] + offset;
          cached_bytes_ -= footprint;
          --cached_blocks_;
          ++returned_;
        }
      }
      lock_.unlock();
      if (ptr == nullptr)
        return released;
      upstream_.deallocate(static_cast<std::byte *>(ptr) - offset, footprint);
      released += footprint;
    }
  }

  /** @brief Sets the cache cap and immediately trims down to it. */
  void set_max_cached_bytes(std::size_t max_bytes) noexcept {
    lock_.lock();
    max_cached_bytes_ = max_bytes;
    lock_.unlock();
    (void)trim(max_bytes);
  }

  [[nodiscard]] softc_allocator_stats stats() noexcept {
    softc_allocator_stats s;
    lock_.lock();
    s.cached_bytes = cached_bytes_;
    s.cached_blocks = cached_blocks_;
    s.cache_hits = hits_;
    s.cache_misses = misses_;
    s.borrowed = borrowed_;
    s.returned_to_upstream = returned_;
    lock_.unlock();
    return s;
  }

private:
  [[nodiscard]] static constexpr std::size_t round_up(std::size_t value, std::size_t align) noexcept {
    return (value + align - 1) & ~(align - 1);
  }

  // The header itself must be aligned, so normal blocks are at least that aligned.
  [[nodiscard]] static constexpr std::size_t normalize_alignment(std::size_t requested) noexcept {
    return requested < alignof(block_header) ? alignof(block_header) : requested;
  }

  [[nodiscard]] static block_header *header_of(void *user) noexcept {
    return reinterpret_cast<block_header *>(static_cast<std::byte *>(user) - sizeof(block_header));
  }

  // Smallest class index whose size is >= target, or bucket_count if target exceeds every class.
  [[nodiscard]] static constexpr std::size_t find_bucket(std::size_t target) noexcept {
    for (std::size_t i = 0; i < bucket_count; ++i) {
      if (bucket_sizes[i] >= target)
        return i;
    }
    return bucket_count;
  }

  // Both pops run with lock_ held and update the cache accounting.
  [[nodiscard]] void *pop_normal(std::size_t idx) noexcept {
    void *ptr = heads_[idx];
    if (ptr == nullptr)
      return nullptr;
    heads_[idx] = *static_cast<void **>(ptr);
    cached_bytes_ -= bucket_sizes[idx] + offset_;
    --cached_blocks_;
    return ptr;
  }

  // True when class j is at most borrow_percent_ larger than class i.
  [[nodiscard]] constexpr bool fits_borrow(std::size_t i, std::size_t j) const noexcept {
    return bucket_sizes[j] * 100 <= bucket_sizes[i] * (100 + borrow_percent_);
  }

  reloco::allocator_ref upstream_;
  std::size_t alignment_;
  std::size_t offset_;
  std::size_t max_cached_bytes_;
  std::size_t borrow_percent_;
  reloco::array<void *, bucket_count> heads_{};
  std::size_t cached_bytes_ = 0;
  std::size_t cached_blocks_ = 0;
  std::uint64_t hits_ = 0;
  std::uint64_t misses_ = 0;
  std::uint64_t borrowed_ = 0;
  std::uint64_t returned_ = 0;
  bool zero_;
  RELOCO_NO_UNIQUE_ADDRESS Lock lock_{};
};

/** @brief Tag identifying the `softc_allocator<Lock, BlockSizes...>` backend. */
template <typename Lock, std::size_t... BlockSizes> struct softc_allocator_tag {};

} // namespace structo

namespace reloco {

template <typename Lock, std::size_t... BlockSizes>
struct allocator_traits<structo::softc_allocator_tag<Lock, BlockSizes...>> {
  using context_type = structo::softc_allocator_context<Lock, BlockSizes...>;

  [[nodiscard]] static result<mem_block> allocate(value_ref<context_type> ctx, std::size_t bytes,
                                                  std::size_t alignment) noexcept {
    return ctx->try_allocate_block(bytes, alignment);
  }

  static void deallocate(value_ref<context_type> ctx, void *ptr, std::size_t bytes) noexcept {
    ctx->deallocate_block(ptr, bytes);
  }

  [[nodiscard]] static result<std::size_t> expand_in_place(value_ref<context_type> ctx, void *ptr, std::size_t old_size,
                                                           std::size_t new_size) noexcept {
    return ctx->try_expand_in_place(ptr, old_size, new_size);
  }

  [[nodiscard]] static result<mem_block> reallocate(value_ref<context_type> ctx, void *ptr, std::size_t old_size,
                                                    std::size_t new_size, std::size_t alignment) noexcept {
    return ctx->try_reallocate_block(ptr, old_size, new_size, alignment);
  }
  // `advise` is intentionally omitted: allocator_ref::can_advise() reports false.
};

} // namespace reloco

namespace structo {

/**
 * @brief Caching size-class allocator; see the file docs. Use `.ref()` wherever a `reloco::allocator_ref` is wanted.
 *
 * `Lock` must be given explicitly (a parameter pack must come last, so it cannot default).
 */
template <typename Lock, std::size_t... BlockSizes> class RELOCO_OWNER softc_allocator {
public:
  constexpr explicit softc_allocator(reloco::allocator_ref upstream,
                                     const softc_allocator_options &options = {}) noexcept
      : context_(upstream, options) {}

  softc_allocator(const softc_allocator &) = delete;
  softc_allocator &operator=(const softc_allocator &) = delete;
  softc_allocator(softc_allocator &&) = delete;
  softc_allocator &operator=(softc_allocator &&) = delete;

  [[nodiscard]] constexpr reloco::allocator_ref ref() & noexcept RELOCO_LIFETIMEBOUND {
    return reloco::allocator_ref(softc_allocator_tag<Lock, BlockSizes...>{}, context_);
  }
  reloco::allocator_ref ref() && = delete;

  /** @brief Gives cached blocks back to upstream until at most @p keep_bytes stay cached; returns bytes released. */
  std::size_t trim(std::size_t keep_bytes = 0) noexcept { return context_.trim(keep_bytes); }

  /** @brief Sets the hard cache cap and trims down to it immediately. */
  void set_max_cached_bytes(std::size_t max_bytes) noexcept { context_.set_max_cached_bytes(max_bytes); }

  [[nodiscard]] softc_allocator_stats stats() noexcept { return context_.stats(); }

private:
  softc_allocator_context<Lock, BlockSizes...> context_;
};

} // namespace structo

RELOCO_END_UNSAFE_BUFFER_USAGE

RELOCO_END_UNSAFE_CODE
