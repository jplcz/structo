<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# `structo::rt` KASAN runtime

`include/structo/runtime/kasan.hpp`

A Kernel AddressSanitizer runtime (generic, shadow-memory KASAN) for kernels,
hypervisors and firmware built with `-fsanitize=kernel-address`. It finds
out-of-bounds accesses to heap, global, stack and `alloca` memory, use after
free, use after scope, and double or invalid frees. Hosted ASan's runtime
needs a C library and its own allocator. This one supplies only what the
compiler calls, plus the calls your allocator makes, and reports through a
`Traits` policy.

```text
BUG: KASAN: slab-out-of-bounds at pc 0xffff800080123456
Write of size 4 at addr 0xffff000001234574
Memory state around the buggy address:
 0xffff000001234400: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
 0xffff000001234480: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
>0xffff000001234500: 00 00 00 00 00 00 00 00 00 00 00 00 00 04 fc fc
                                                             ^
 0xffff000001234580: fc fc fc fc 00 00 00 00 00 00 00 00 00 00 00 00
 0xffff000001234600: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
```

## How it works

Each 8-byte granule of memory has one shadow byte at
`(address >> 3) + shadow_offset`:

| Shadow | Meaning |
|---|---|
| `00` | All 8 bytes accessible |
| `01`-`07` | Only the first N bytes accessible |
| `fc` / `fe` | Heap or page redzone (`slab-out-of-bounds`) |
| `fb` / `ff` | Freed heap object or page (`use-after-free`) |
| `f9` | Global redzone (`global-out-of-bounds`) |
| `f1` `f2` `f3` | Stack redzones (`stack-out-of-bounds`) |
| `f8` | Local after its scope (`use-after-scope`) |
| `ca` `cb` | `alloca` redzones (`alloca-out-of-bounds`) |

The compiler checks the shadow before every load and store. In outline mode
it calls `__asan_load4_noabort` and friends; in inline mode it reads the
shadow itself and calls `__asan_report_*` only for bad accesses. Stack frames
always write their own redzones inline. The runtime poisons global redzones
when each translation unit registers its globals, and poisons `alloca`
blocks. Your allocator marks heap memory.

## Setup

Expand the macros in exactly one `.cpp` file compiled **without**
`-fsanitize=kernel-address`:

```cpp
#include <structo/runtime/kasan.hpp>

std::atomic<bool> kasan_ready{false}; // true once the shadow is mapped

struct kernel_kasan_traits {
  // Required: equal to -fasan-shadow-offset (GCC) / -mllvm -asan-mapping-offset (Clang).
  static constexpr std::uintptr_t shadow_offset = 0xdfff800000000000;
  // Optional: while false, nothing is checked and the shadow is not touched.
  static bool enabled() noexcept { return kasan_ready.load(std::memory_order_relaxed); }
  // Optional: false for memory without shadow (MMIO, user space); not checked.
  static bool has_shadow(std::uintptr_t address, std::size_t size) noexcept;
  // Required.
  static void report(const structo::rt::kasan_report &r) noexcept {
    microfmt::format_to(console_sink(), "{}\n", r);
  }
  // Optional: after report() in no-recover mode. The default traps.
  [[noreturn]] static void halt(const structo::rt::kasan_report &) noexcept;
  // Optional (default false): report every bug, not only the first.
  static constexpr bool multi_shot = true;
  // Optional (default 64 KiB): farthest pointer pair GCC's pointer-compare checks scan.
  static constexpr std::size_t pointer_pair_limit = 64 * 1024;
};

STRUCTO_KASAN_RUNTIME(kernel_kasan_traits)
STRUCTO_KASAN_MEM_INTRINSICS(kernel_kasan_traits) // optional, see below
```

Map the shadow for the whole tracked range before `enabled()` returns true.
Zero-filled shadow means "all accessible", which is the right starting state.
Linux maps one zero page many times early in boot and real pages once memory
is available. In inline mode, instrumented code reads the shadow without
asking the runtime, so the shadow must exist before any instrumented code
runs.

Compile the rest of the image with:

| | GCC | Clang |
|---|---|---|
| Enable | `-fsanitize=kernel-address` | `-fsanitize=kernel-address` |
| Shadow offset | `-fasan-shadow-offset=X` | `-mllvm -asan-mapping-offset=X` |
| Globals and stack | `--param asan-globals=1 --param asan-stack=1` | `-mllvm -asan-stack=1` |
| Outline mode | `--param asan-instrumentation-with-call-threshold=0` | `-mllvm -asan-instrumentation-with-call-threshold=0` |
| Halt on first bug | `-fno-sanitize-recover=kernel-address` | `-mllvm -asan-recover=0` |
| Checked `mem*` | make your `memcpy` call `kasan_runtime::check` | `-mllvm -asan-kernel-mem-intrinsic-prefix=1` + `STRUCTO_KASAN_MEM_INTRINSICS` |

GCC does not instrument `alloca` or VLAs under `kernel-address`; Clang does.

## Mapping shadow on demand

The shadow of a 64-bit kernel's address space is far too large to back with
memory. As in Linux, unused shadow can map one shared, read-only **zero
page**. Zero shadow means "accessible", so memory there is simply not
checked. Real shadow pages are mapped only where memory is in use: vmalloc
areas, hot-added memory, the linear map once RAM is known.

```cpp
struct kernel_kasan_traits {
  // ... as above, plus:
  // Back this shadow page with a zeroed, writable page, unless it already has one
  // (two CPUs populating neighbours may ask for the same page). False: out of memory.
  static bool map_shadow_page(std::uintptr_t shadow_page) noexcept;
  // Point it back at the zero page and free the page it had.
  static void unmap_shadow_page(std::uintptr_t shadow_page) noexcept;
  static constexpr std::size_t shadow_page_size = 4096; // optional, the default
};

using kasan = structo::rt::kasan_runtime<kernel_kasan_traits>;

// Boot: map the zero page over everything the shadow could describe.
auto all = kasan::shadow_pages(kernel_space_begin, kernel_space_size);

// vmalloc: give the new area real shadow, accessible...
if (!kasan::populate(area, size)) { /* out of memory */ }
// ...or poisoned until its pages are handed out:
kasan::populate(area, size, structo::rt::kasan_shadow::page_free);

// vfree / hot-remove: shadow pages that describe only this area go back to the zero page.
kasan::release(area, size);
```

| Call | Effect |
|---|---|
| `shadow_pages(addr, size)` | Shadow pages describing any byte of the range |
| `exclusive_shadow_pages(addr, size)` | Shadow pages describing only bytes of the range (what `release` unmaps) |
| `populate(addr, size, fill = 0)` | Maps every shadow page of the range, then sets the range's shadow to `fill` |
| `release(addr, size, freed = page_free)` | Unmaps the exclusive pages; sets the range's part of shared edge pages to `freed` |

One shadow page describes 32 KiB of memory (with 4 KiB pages). Neighbouring
regions can share an edge page. Fresh pages start out zero, so `populate`
never changes the meaning of a neighbour's shadow. `release` only hands back
pages no neighbour uses, and leaves edge pages mapped.

The rules:

- Shadow writes skip bytes that already hold the value. Unpoisoning memory
  whose shadow is the zero page (or `on_alloc` of memory there) therefore
  never writes to it. Poisoning it would write, and fault, so `populate`
  first.
- A released range reads as accessible. Unmap the memory itself, so accesses
  fault, or populate it again before reuse.
- `release` unmaps pages only if `shadow_offset` is a multiple of the shadow
  page size (true for the usual offsets). Otherwise it only poisons.
- `populate` and `release` work before `enabled()` returns true, so early
  boot can map shadow.

## Allocators

Objects must start on an 8-byte boundary.

```cpp
using kasan = structo::rt::kasan_runtime<kernel_kasan_traits>;

void *kmalloc(std::size_t size) {
  void *p = slab_alloc(size, &usable);
  kasan::on_alloc(addr(p), size, usable); // first `size` bytes accessible, the rest a redzone
  return p;
}

void kfree(void *p) {
  if (!kasan::on_free(addr(p), usable_size(p))) {
    return; // double or invalid free: reported, do not free
  }
  quarantine.push({addr(p), usable_size(p)}, [](auto e) noexcept { slab_free(e.address); });
}
```

| Call | Use |
|---|---|
| `on_alloc(addr, requested, usable, redzone = heap_redzone)` | New object |
| `on_free(addr, usable, freed = heap_free)` | Free; false on double or invalid free |
| `poison(addr, size, code)` / `unpoison(addr, size)` | Pages and other regions (`kasan_shadow::page_free`) |
| `check(addr, size, is_write, return_address)` | Accesses the compiler cannot see (your `memcpy`, DMA buffers) |
| `kasan_quarantine<N>(max_bytes)` | Keeps freed blocks poisoned longer before reuse |
| `rearm()` | Allow another report when `multi_shot` is off |

## Containers and manual poisoning

The runtime also defines the public annotation API from
`<sanitizer/common_interface_defs.h>` and `<sanitizer/asan_interface.h>`.
C++ standard libraries call it whenever they see ASan enabled, which includes
kernel-address builds:

- libc++ `vector`, `string` and `deque` (and libstdc++ `vector` with
  `-D_GLIBCXX_SANITIZE_VECTOR=1`) mark their unused capacity, so reading past
  `size()` but inside `capacity()` reports `container-overflow`. Covered:
  `__sanitizer_annotate_contiguous_container`, the double-ended variant, and
  the `verify` and `find_bad_address` functions.
- Pool and arena allocators can use `ASAN_POISON_MEMORY_REGION` /
  `ASAN_UNPOISON_MEMORY_REGION` (`use-after-poison`), and query with
  `__asan_address_is_poisoned` and `__asan_region_is_poisoned`.

The shadow only describes how many bytes at the start of each 8-byte granule
are accessible. So the granule holding a `deque`'s first element is accessible
from its start, and the last granule of a container's storage is left alone
when it is shared with accessible data that follows it. As in ASan, a few
bytes there go unchecked.

These functions are declared without `noexcept` in the official headers, so
the runtime defines them that way, and a handler file can include those
headers.

## Pointer pairs (GCC)

GCC's `-fsanitize=kernel-address,pointer-compare,pointer-subtract` calls
`__sanitizer_ptr_cmp` and `__sanitizer_ptr_sub` for `<`, `>`, `<=`, `>=` and
`-` on pointers. If an inaccessible byte (a redzone) lies between the two
pointers, they point into different objects and the runtime reports
`invalid-pointer-pair`. Equal or null pointers, untracked memory, and pairs
more than `Traits::pointer_pair_limit` bytes apart (default 64 KiB) are not
checked. This only works for objects that have redzones, so the allocator
must leave some between objects. Clang offers these checks only with
user-space `-fsanitize=address`.

## Reports

`kasan_report` carries the bug kind, the access (address, size, read or
write), the first bad byte, the caller's address and a copy of the
surrounding shadow. It needs no access to the shadow to be formatted, so it
can be printed after the fact. For globals it also names the variable, its
size and, with GCC, the file and line:

```text
The buggy address belongs to the variable table+0x28/0x28 (drivers/foo.c:12)
```

By default only the first bug is reported, as in Linux; later reports are
usually consequences of it. Reports cannot nest: a check that fails while
`report()` runs is skipped.

## Limits

- Reads and writes that stay inside one granule's accessible bytes, and
  accesses that jump over a redzone into another live object, are not
  detected (true of every shadow-based ASan).
- Stack bugs are reported by kind only; stack frames are not described.
- Globals are described for up to `STRUCTO_KASAN_GLOBAL_TABLES` (default
  1024) registering translation units. Later ones still get redzones.
- Use-after-return is not detected. GCC's `--param asan-use-after-return=1`
  links (`__asan_stack_malloc_N` returns 0, so frames stay on the real
  stack); Clang ignores use-after-return in kernel mode.
- Software and hardware tag-based KASAN modes are not supported.
- `__asan_handle_no_return` does nothing, so code that unwinds instrumented
  frames (exceptions, `longjmp`) can leave stale stack poison.
