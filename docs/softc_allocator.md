# softc_allocator

`include/structo/softc_allocator.hpp` — a caching size-class `reloco::allocator_ref` backend for objects
that are allocated and freed repeatedly with a few fixed sizes (FreeBSD softc / `malloc(M_ZERO)` / `free`
churn). Freed blocks are kept on per-class intrusive free lists instead of going back to upstream.

## API

| Item | Meaning |
|------|---------|
| `softc_allocator<Lock, BlockSizes...>(upstream, options)` | Owner; not copyable/movable. `Lock` has `lock()/unlock()` (`reloco::null_mutex`, a spin lock, ...). |
| `ref() &` | Lifetime-bound `reloco::allocator_ref` (drop-in; `ref() &&` is deleted). Unsafe when `Lock` is not Sync (`reloco::null_mutex`): the handle must stay on the allocator's thread. |
| `trim(keep_bytes = 0)` | Returns cached blocks to upstream, largest class first, until <= `keep_bytes` stay cached; returns bytes released. |
| `set_max_cached_bytes(n)` | Sets the hard cap and trims to it. |
| `stats()` | `cached_bytes`, `cached_blocks`, `cache_hits`, `cache_misses`, `borrowed`, `returned_to_upstream`. |
| `softc_allocator_options` | `alignment` (default `max_align_t`), `max_cached_bytes` (default unlimited), `zero_on_allocate`, `borrow_percent` (default 0 = off). |

## Rules

1. `BlockSizes...` strictly ascending, each `>= sizeof(void*)` (free-list link lives in the block). Checked by `static_assert`.
   Rationale: classes are found by linear scan; the link needs a word.
2. A request is rounded up to the smallest class that fits; `mem_block::size` is the class size. Rationale: nearby sizes share a list.
3. Requests larger than the biggest class go straight to upstream (no header, never cached).
4. Every class block carries a 16-byte (64-bit) header before the user pointer: `{offset, class}`. Cached blocks are
   accounted by their footprint (`class + offset`), which is what `max_cached_bytes`/`trim` measure.
5. `alignment <= options.alignment` uses normal, cacheable blocks. A larger alignment `A` is rare, so it is never cached:
   it takes `class + A` bytes from upstream aligned to `A` and `deallocate()` returns it to upstream immediately (the header recognises it).
5a. Borrowing: with `borrow_percent = P`, a miss in class *i* may pop a cached block from the next larger classes *j*
   while `size[j] <= size[i] * (100 + P) / 100` (e.g. P=25: a 128-byte request can get a 160-byte block).
   `mem_block::size` is the real size; the block returns to its own class on free. Never applied to over-aligned requests.
   Rationale: avoids upstream calls when a near-size class has idle blocks, at the cost of bounded internal waste.
6. Pass `deallocate()` a size in `[requested, mem_block::size]`; it only decides class-vs-oversize.
7. Upstream is never called with the lock held; upstream must outlive the allocator and accept the exact footprint size on free.
8. `zero_on_allocate` zeroes the user area of class blocks (cached blocks are dirty otherwise).
9. `expand_in_place` succeeds without copy within the class size (disabled under ASAN); `reallocate` is allocate+copy+free.
10. The destructor trims everything; blocks still allocated stay the caller's responsibility.

Opt-out: use plain upstream for one-off large objects (they bypass caching automatically).

## Example

```cpp
// Classes = sizes of the softcs this subsystem allocates, ascending.
struct uart_softc { char d[200]; };
struct mmc_softc { char d[1000]; };

structo::softc_allocator_options opts;
opts.alignment = 16;               // normal block alignment
opts.max_cached_bytes = 256 * 1024; // never keep more than 256 KiB cached
opts.zero_on_allocate = true;       // M_ZERO semantics
opts.borrow_percent = 25;           // an empty class may take a cached block up to 25% larger

// spin_lock: allocator may be called from several CPUs. Upstream = kernel malloc wrapper.
structo::softc_allocator<reloco::spin_lock, sizeof(uart_softc), sizeof(mmc_softc)> softcs(
    reloco::default_allocator(), opts);

reloco::allocator_ref ref = softcs.ref();
auto blk = ref.allocate(sizeof(uart_softc), 16); // 1st: upstream; afterwards: cache hit
ref.deallocate(blk->ptr, blk->size);             // back onto the uart_softc free list
softcs.trim(64 * 1024);                          // low-memory handler: keep <= 64 KiB cached
```

## Integration

Hand `softcs.ref()` to anything taking an `allocator_ref` (e.g. device-object allocation in a kobj/newbus layer); wire `trim()` to the kernel's low-memory event.
