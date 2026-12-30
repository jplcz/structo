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
 *   lets over-aligned blocks be recognised and freed to upstream. A freed normal block is not returned to the upstream
 * allocator: it is pushed onto its class's intrusive singly-linked free list (the link lives in the first word of the
 * free block's user area, so there is no extra allocation). The next `allocate()` of that class pops it with no
 * upstream call.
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
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/pool_allocator.hpp>
#include <reloco/send_sync.hpp>
#include <reloco/unique_lock.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>

// Blocks carry an in-band header and free blocks are threaded onto intrusive lists through their own memory: each
// place that touches them says why it is sound. Functions taking a block are unsafe (the caller vouches for it), as
// in reloco's bucket_allocator; callers use the checked API through `allocator_ref`.

namespace structo {

/** @brief Runtime options of `softc_allocator`. */
struct softc_allocator_options {
  std::size_t alignment = alignof(std::max_align_t); ///< Alignment of normal blocks (power of two).
  std::size_t max_cached_bytes = ~std::size_t{0};    ///< Hard cap on upstream bytes kept in the free lists.
  bool zero_on_allocate = false;                     ///< Zero every block handed out from a size class.
  /// A miss in class i may take a cached block from a larger class j when `size[j] <= size[i] * (100 + pct) / 100`.
  /// 0 (default) disables borrowing.
  std::size_t borrow_percent = 0;
};

/** @brief Snapshot of the allocator's bookkeeping, see `softc_allocator::stats()`. */
struct softc_allocator_stats {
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
  constexpr explicit softc_allocator_context(reloco::allocator_ref upstream RELOCO_LIFETIMEBOUND,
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

  RELOCO_UNSAFE("callers free the block exactly once, through this context")
  [[nodiscard]] reloco::result<reloco::mem_block>
  try_allocate_block(std::size_t bytes, std::size_t alignment) const noexcept RELOCO_LIFETIMEBOUND {
    const std::size_t idx = find_bucket(bytes);
    if (idx == bucket_count) {
      RELOCO_UNSAFE("the request is too large for any class, so upstream_ serves it; allocate takes no block of ours") {
        return upstream_.allocate(bytes, alignment);
      }
    }

    const bool over = alignment > alignment_;
    std::size_t cls = idx;
    void *ptr = nullptr;
    if (!over) {
      // Over-aligned blocks are rare and never cached, so only normal blocks look at the free lists.
      const reloco::unique_lock<Lock> locked(lock_);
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
    }
    const std::size_t size = bucket_sizes[cls];

    if (ptr == nullptr) {
      // Never hold lock_ across the upstream call: it may block or sleep.
      const std::size_t offset = over ? alignment : offset_;
      reloco::result<reloco::mem_block> fresh = reloco::unexpected(reloco::error::allocation_failed);
      RELOCO_UNSAFE("a fresh block from upstream_; allocate takes no block of ours") {
        const auto whole = reloco::checked_add(size, offset);
        fresh = whole ? upstream_.allocate(*whole, over ? alignment : alignment_)
                      : reloco::result<reloco::mem_block>(reloco::unexpected(whole.error()));
      }
      if (!fresh)
        return reloco::unexpected(fresh.error());
      RELOCO_UNSAFE("fresh holds size + offset bytes, aligned to offset (at least the header's alignment): the user "
                    "pointer is offset bytes in, and its header sits just before it") {
        ptr = static_cast<std::byte *>(fresh->ptr) + offset;
        header_of(ptr) = block_header{offset, cls};
      }
    }
    RELOCO_UNSAFE("ptr is a class block of size bytes, handed to the caller as such") {
      if (zero_)
        std::memset(ptr, 0, size);
      return reloco::mem_block{ptr, size};
    }
  }

  RELOCO_UNSAFE("callers pass a block this allocator returned, with a size in [requested, block size], and do not "
                "use it afterwards")
  void deallocate_block(void *ptr RELOCO_LIFETIME_CAPTURE_BY_THIS, std::size_t bytes) const noexcept {
    if (find_bucket(bytes) == bucket_count) {
      RELOCO_UNSAFE("this function's contract: its size says upstream_ handed it out directly, with bytes") {
        upstream_.deallocate(ptr, bytes);
      }
      return;
    }
    block_header hdr{};
    RELOCO_UNSAFE("this function's contract: ptr is a class block of ours, so its header precedes it") {
      hdr = header_of(ptr);
    }
    const std::size_t footprint = reloco::saturating_sum(bucket_sizes[hdr.cls], hdr.offset);

    bool keep = false;
    {
      const reloco::unique_lock<Lock> locked(lock_);
      // Over-aligned blocks (offset != offset_) are never cached.
      keep =
          hdr.offset == offset_ && cached_bytes_ <= max_cached_bytes_ && footprint <= max_cached_bytes_ - cached_bytes_;
      if (keep) {
        RELOCO_UNSAFE("this function's contract: the caller gave the block up, so its first word (at least a pointer "
                      "wide, by the class sizes' rule) links it into its class's free list") {
          *static_cast<void **>(ptr) = heads_[hdr.cls];
        }
        heads_[hdr.cls] = ptr;
        cached_bytes_ += footprint;
        ++cached_blocks_;
      } else {
        ++returned_;
      }
    }

    if (!keep) {
      RELOCO_UNSAFE("this function's contract: the block came from upstream_ offset bytes in, with footprint bytes") {
        upstream_.deallocate(static_cast<std::byte *>(ptr) - hdr.offset, footprint);
      }
    }
  }

  [[nodiscard]] RELOCO_UNSAFE("callers pass a live block this allocator returned, with its current size")
      reloco::result<std::size_t> try_expand_in_place(void *ptr, std::size_t old_size,
                                                      std::size_t new_size) const noexcept {
    const std::size_t idx = find_bucket(old_size);
    if (idx == bucket_count) {
      if (!upstream_.can_expand_in_place())
        return reloco::unexpected(reloco::error::allocation_failed);
      RELOCO_UNSAFE("this function's contract: its size says upstream_ handed it out directly, with old_size") {
        return upstream_.expand_in_place(ptr, old_size, new_size);
      }
    }
#if !RELOCO_ASAN_ENABLED
    // The block's real class comes from its header (a borrowed block is larger than find_bucket(old_size) suggests),
    // so growing within it needs no copy. Compiled out under AddressSanitizer so instrumented runs keep
    // exercising the real allocate/copy/free path.
    RELOCO_UNSAFE("this function's contract: ptr is a live class block of ours, so its header precedes it") {
      if (new_size <= bucket_sizes[header_of(ptr).cls])
        return new_size;
    }
#endif
    return reloco::unexpected(reloco::error::allocation_failed);
  }

  [[nodiscard]] RELOCO_UNSAFE(
      "callers pass a live block this allocator returned, with its size, and use only the result afterwards")
      reloco::result<reloco::mem_block> try_reallocate_block(
          void *ptr RELOCO_LIFETIME_CAPTURE_BY_THIS RELOCO_LIFETIMEBOUND, std::size_t old_size, std::size_t new_size,
          std::size_t alignment) const noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE(
        "callers pass a live block this allocator returned, with its size, and use only the result afterwards") {
      if (find_bucket(old_size) == bucket_count) {
        if (!upstream_.can_reallocate())
          return reloco::unexpected(reloco::error::allocation_failed);
        RELOCO_UNSAFE("this function's contract: its size says upstream_ handed it out directly, with old_size") {
          return upstream_.reallocate(ptr, old_size, new_size, alignment);
        }
      }
      auto grown = try_allocate_block(new_size, alignment);
      if (!grown)
        return grown;
      RELOCO_UNSAFE("this function's contract: ptr is a live block with old_size bytes; the new block holds at least "
                    "new_size, and the copy covers the smaller; the old block is given back once") {
        std::memcpy(grown->ptr, ptr, old_size < new_size ? old_size : new_size);
        deallocate_block(ptr, old_size);
      }
      return grown;
    }
  }

  /** @brief Returns cached blocks to upstream, largest class first, until at most @p keep_bytes stay cached.
   * @return Upstream bytes handed back. Blocks that are currently allocated are never touched. */
  std::size_t trim(std::size_t keep_bytes = 0) noexcept {
    std::size_t released = 0;
    for (;;) {
      void *ptr = nullptr;
      std::size_t footprint = 0;
      std::size_t offset = 0;
      {
        const reloco::unique_lock<Lock> locked(lock_);
        if (cached_bytes_ > keep_bytes) {
          for (std::size_t i = bucket_count; i-- > 0 && ptr == nullptr;) {
            ptr = pop_normal(i);
            if (ptr == nullptr)
              continue;
            offset = offset_;
            footprint = bucket_sizes[i] + offset;
            ++returned_;
          }
        }
      }
      if (ptr == nullptr)
        return released;
      RELOCO_UNSAFE("ptr was just taken off a free list: a cached class block of ours, which upstream_ handed out "
                    "offset bytes before it, with footprint bytes") {
        upstream_.deallocate(static_cast<std::byte *>(ptr) - offset, footprint);
      }
      released += footprint;
    }
  }

  /** @brief Sets the cache cap and immediately trims down to it. */
  void set_max_cached_bytes(std::size_t max_bytes) noexcept {
    {
      const reloco::unique_lock<Lock> locked(lock_);
      max_cached_bytes_ = max_bytes;
    }
    (void)trim(max_bytes);
  }

  [[nodiscard]] softc_allocator_stats stats() const noexcept {
    softc_allocator_stats s;
    const reloco::unique_lock<Lock> locked(lock_);
    s.cached_bytes = cached_bytes_;
    s.cached_blocks = cached_blocks_;
    s.cache_hits = hits_;
    s.cache_misses = misses_;
    s.borrowed = borrowed_;
    s.returned_to_upstream = returned_;
    return s;
  }

private:
  [[nodiscard]] static constexpr std::size_t round_up(std::size_t value, std::size_t align) noexcept {
    return reloco::next_multiple_of(value, align);
  }

  // The header itself must be aligned, so normal blocks are at least that aligned.
  [[nodiscard]] static constexpr std::size_t normalize_alignment(std::size_t requested) noexcept {
    return requested < alignof(block_header) ? alignof(block_header) : requested;
  }

  // The header of a class block: just before its user pointer.
  RELOCO_UNSAFE("user is a class block of this context, whose header precedes it")
  [[nodiscard]] static block_header &header_of(void *user RELOCO_LIFETIMEBOUND) noexcept {
    RELOCO_UNSAFE("this function's contract: the header sits sizeof(block_header) bytes before user, aligned") {
      return *reinterpret_cast<block_header *>(static_cast<std::byte *>(user) - sizeof(block_header));
    }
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
  [[nodiscard]] void *pop_normal(std::size_t idx) const noexcept RELOCO_LIFETIMEBOUND {
    void *ptr = heads_[idx];
    if (ptr == nullptr)
      return nullptr;
    RELOCO_UNSAFE("a cached block's first word links the next one in its class (deallocate_block stored it)") {
      heads_[idx] = *static_cast<void **>(ptr);
    }
    cached_bytes_ -= bucket_sizes[idx] + offset_;
    --cached_blocks_;
    return ptr;
  }

  // True when class j is at most borrow_percent_ larger than class i.
  [[nodiscard]] constexpr bool fits_borrow(std::size_t i, std::size_t j) const noexcept {
    return reloco::saturating_product(bucket_sizes[j], 100U) <=
           reloco::saturating_product(bucket_sizes[i], reloco::saturating_sum(borrow_percent_, 100U));
  }

  reloco::allocator_ref upstream_;
  std::size_t alignment_;
  std::size_t offset_;
  std::size_t max_cached_bytes_;
  std::size_t borrow_percent_;
  // The free lists and their accounting change through shared access (allocator operations take `&self`), each only
  // under lock_.
  RELOCO_UNSAFE("changed only under lock_, and no reference to it leaves a call")
  mutable reloco::array<void *, bucket_count> heads_{};
  RELOCO_UNSAFE("changed only under lock_, and no reference to it leaves a call")
  mutable std::size_t cached_bytes_ = 0;
  RELOCO_UNSAFE("changed only under lock_, and no reference to it leaves a call")
  mutable std::size_t cached_blocks_ = 0;
  RELOCO_UNSAFE("changed only under lock_, and no reference to it leaves a call")
  mutable std::uint64_t hits_ = 0;
  RELOCO_UNSAFE("changed only under lock_, and no reference to it leaves a call")
  mutable std::uint64_t misses_ = 0;
  RELOCO_UNSAFE("changed only under lock_, and no reference to it leaves a call")
  mutable std::uint64_t borrowed_ = 0;
  RELOCO_UNSAFE("changed only under lock_, and no reference to it leaves a call")
  mutable std::uint64_t returned_ = 0;
  bool zero_;
  RELOCO_UNSAFE("a lock synchronizes itself: allocating through a shared context only locks and unlocks it")
  RELOCO_NO_UNIQUE_ADDRESS mutable Lock lock_{};
};

/** @brief Tag identifying the `softc_allocator<Lock, BlockSizes...>` backend. */
template <typename Lock, std::size_t... BlockSizes> struct softc_allocator_tag {};

} // namespace structo

namespace reloco {

template <typename Lock, std::size_t... BlockSizes>
struct allocator_traits<structo::softc_allocator_tag<Lock, BlockSizes...>> {
  using context_type = structo::softc_allocator_context<Lock, BlockSizes...>;

  RELOCO_UNSAFE("callers free the block exactly once, through this allocator")
  [[nodiscard]] static result<mem_block> allocate(value_ref<const context_type> ctx, std::size_t bytes,
                                                  std::size_t alignment) noexcept {
    RELOCO_UNSAFE(
        "ctx is the context this handle was built from, which outlives the handle (allocator_ref's contract)") {
      return ctx->try_allocate_block(bytes, alignment);
    }
  }

  RELOCO_UNSAFE("callers pass a block this allocator returned, with its size, and do not use it afterwards")
  static void deallocate(value_ref<const context_type> ctx, void *ptr, std::size_t bytes) noexcept {
    RELOCO_UNSAFE("ctx is the context this handle was built from, which outlives the handle (allocator_ref's "
                  "contract); the caller passes a block from it (this function's contract)") {
      ctx->deallocate_block(ptr, bytes);
    }
  }

  [[nodiscard]] RELOCO_UNSAFE("callers pass a live block this allocator returned, with its current size") static result<
      std::size_t> expand_in_place(value_ref<const context_type> ctx, void *ptr, std::size_t old_size,
                                   std::size_t new_size) noexcept {
    RELOCO_UNSAFE("ctx is the context this handle was built from, which outlives the handle (allocator_ref's "
                  "contract); the caller passes a live block from it (this function's contract)") {
      return ctx->try_expand_in_place(ptr, old_size, new_size);
    }
  }

  [[nodiscard]] RELOCO_UNSAFE(
      "callers pass a live block this allocator returned, with its size, and use only the "
      "result afterwards") static result<mem_block> reallocate(value_ref<const context_type> ctx,
                                                               void *ptr RELOCO_LIFETIMEBOUND, std::size_t old_size,
                                                               std::size_t new_size, std::size_t alignment) noexcept {
    RELOCO_UNSAFE("ctx is the context this handle was built from, which outlives the handle (allocator_ref's "
                  "contract); the caller passes a live block from it (this function's contract)") {
      return ctx->try_reallocate_block(ptr, old_size, new_size, alignment);
    }
  }
  // `advise` is intentionally omitted: allocator_ref::can_advise() reports false.
};

template <typename Lock, std::size_t... BlockSizes>
struct RELOCO_UNSAFE("every change to its free lists and counters happens under its Lock, so it is Sync when the "
                     "Lock is")
    is_sync<structo::softc_allocator_context<Lock, BlockSizes...>> : std::bool_constant<is_sync_v<Lock>> {};

} // namespace reloco

namespace structo {

/**
 * @brief Caching size-class allocator; see the file docs. Use `.ref()` wherever a `reloco::allocator_ref` is wanted.
 *
 * `Lock` must be given explicitly (a parameter pack must come last, so it cannot default).
 */
template <typename Lock, std::size_t... BlockSizes> class RELOCO_OWNER softc_allocator {
public:
  constexpr explicit softc_allocator(reloco::allocator_ref upstream RELOCO_LIFETIMEBOUND,
                                     const softc_allocator_options &options = {}) noexcept
      : context_(upstream, options) {}

  softc_allocator(const softc_allocator &) = delete;
  softc_allocator &operator=(const softc_allocator &) = delete;
  softc_allocator(softc_allocator &&) = delete;
  softc_allocator &operator=(softc_allocator &&) = delete;

  /** @brief A handle to the allocator, which is Sync: `Lock` is a real lock. */
  template <typename L = Lock, std::enable_if_t<reloco::is_sync_v<L>, int> = 0>
  [[nodiscard]] constexpr reloco::allocator_ref ref() const & noexcept RELOCO_LIFETIMEBOUND {
    return reloco::allocator_ref(softc_allocator_tag<Lock, BlockSizes...>{}, context_);
  }
  /** @brief A handle to the allocator, which is not Sync: `Lock` excludes nothing (see
   * `reloco::allocator_ref::unsynchronized`). */
  template <typename L = Lock, std::enable_if_t<!reloco::is_sync_v<L>, int> = 0>
  [[nodiscard]] RELOCO_UNSAFE("callers keep the handle, and every container built from it, on this allocator's "
                              "thread: the lock excludes nothing") constexpr reloco::allocator_ref
      ref() const & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("this function is itself unsafe, with the same contract") {
      return reloco::allocator_ref::unsynchronized(softc_allocator_tag<Lock, BlockSizes...>{}, context_);
    }
  }
  reloco::allocator_ref ref() const && = delete;

  /** @brief Gives cached blocks back to upstream until at most @p keep_bytes stay cached; returns bytes released. */
  std::size_t trim(std::size_t keep_bytes = 0) noexcept { return context_.trim(keep_bytes); }

  /** @brief Sets the hard cache cap and trims down to it immediately. */
  void set_max_cached_bytes(std::size_t max_bytes) noexcept { context_.set_max_cached_bytes(max_bytes); }

  [[nodiscard]] softc_allocator_stats stats() const noexcept { return context_.stats(); }

private:
  softc_allocator_context<Lock, BlockSizes...> context_;
};

} // namespace structo
