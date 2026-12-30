// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file runtime/kasan.hpp
 * @brief A Kernel AddressSanitizer runtime (generic, shadow-memory KASAN) for kernels, hypervisors and firmware
 * built with `-fsanitize=kernel-address`: out-of-bounds accesses to heap, global and stack objects, use-after-free
 * and use-after-scope, double and invalid frees.
 *
 * Every 8-byte granule of memory has one shadow byte at `(address >> 3) + Traits::shadow_offset`: 0 means all
 * 8 bytes are accessible, 1-7 that only the first N are, and a value of 0x80 or more that none is, the value saying
 * why (`kasan_shadow`). The compiler checks the shadow before each load and store, either inline or by calling
 * `__asan_load4_noabort` and friends; this header provides those functions, poisons global redzones and `alloca`
 * blocks, offers the calls an allocator makes to mark memory (`kasan_runtime::on_alloc`, `on_free`), and reports
 * bad accesses as `kasan_report`, which `formatter<kasan_report>` prints in the familiar Linux layout:
 *
 * @code{.txt}
 * BUG: KASAN: slab-out-of-bounds at pc 0xffff800080123456
 * Write of size 4 at addr 0xffff000001234574
 * Memory state around the buggy address:
 *  0xffff000001234400: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
 *  0xffff000001234480: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
 * >0xffff000001234500: 00 00 00 00 00 00 00 00 00 00 00 00 00 04 fc fc
 *                                                             ^
 *  0xffff000001234580: fc fc fc fc 00 00 00 00 00 00 00 00 00 00 00 00
 *  0xffff000001234600: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
 * @endcode
 *
 * ## Setup
 *
 * Put the handler definitions in exactly one `.cpp` file compiled **without** `-fsanitize=kernel-address` (the
 * runtime functions are also marked `no_sanitize_address`, so the inline helpers stay unchecked when an
 * instrumented allocator calls them):
 * @code
 * #include <structo/runtime/kasan.hpp>
 *
 * std::atomic<bool> kasan_ready{false}; // set once the shadow is mapped
 *
 * struct kernel_kasan_traits {
 *   // Required: must equal -fasan-shadow-offset (GCC) / -mllvm -asan-mapping-offset (Clang).
 *   static constexpr std::uintptr_t shadow_offset = 0xdfff800000000000;
 *   // Optional: while false, accesses are not checked and shadow updates are skipped (before the shadow is mapped).
 *   static bool enabled() noexcept { return kasan_ready.load(std::memory_order_relaxed); }
 *   // Optional: false for memory without shadow (MMIO, user space); such accesses are not checked.
 *   static bool has_shadow(std::uintptr_t address, std::size_t size) noexcept {
 *     return address >= 0xffff000000000000 && size <= ~address;
 *   }
 *   // Required: one report; formatting it with {} gives the multi-line text.
 *   static void report(const structo::rt::kasan_report &r) noexcept {
 *     microfmt::format_to(console_sink(), "{}\n", r);
 *   }
 *   // Optional: after report() under -fno-sanitize-recover=kernel-address. The default traps.
 *   [[noreturn]] static void halt(const structo::rt::kasan_report &) noexcept { kernel_panic("KASAN"); }
 *   // Optional (default false): report every bug, not only the first one.
 *   static constexpr bool multi_shot = true;
 *   // Optional (default 64 KiB): farthest apart pointers GCC's pointer-compare check scans between.
 *   static constexpr std::size_t pointer_pair_limit = 64 * 1024;
 * };
 *
 * STRUCTO_KASAN_RUNTIME(kernel_kasan_traits)
 * STRUCTO_KASAN_MEM_INTRINSICS(kernel_kasan_traits) // optional: checked __asan_memcpy/memset/memmove
 * @endcode
 *
 * The rest of the image: GCC `-fsanitize=kernel-address -fasan-shadow-offset=X --param asan-globals=1
 * --param asan-stack=1`; Clang `-fsanitize=kernel-address -mllvm -asan-mapping-offset=X -mllvm -asan-stack=1`
 * (`-mllvm -asan-kernel-mem-intrinsic-prefix=1` to route `memcpy`/`memset`/`memmove` through
 * `STRUCTO_KASAN_MEM_INTRINSICS`; with GCC, make the kernel's own `memcpy` call `kasan_runtime::check`). Outline
 * mode (GCC `--param asan-instrumentation-with-call-threshold=0`, Clang `-mllvm
 * -asan-instrumentation-with-call-threshold=0`) makes smaller code and calls into this runtime for every access;
 * inline mode reads the shadow itself, so the shadow must be mapped before any instrumented code runs. Stack
 * instrumentation always writes the shadow inline.
 *
 * The shadow for the whole tracked address range must be mapped before `enabled()` returns true: zero-filled
 * (everything accessible) is the right initial state; Linux maps one zero page many times early and real pages once
 * memory is up.
 *
 * ## Mapping shadow on demand
 *
 * The shadow of the whole tracked range need not be real memory. As in Linux, unused shadow can map one shared,
 * read-only zero page (which reads as "all accessible"), and real pages be mapped only where memory is in use:
 * give `Traits` `map_shadow_page(page)` (back the shadow page with a zeroed writable page, unless it already has one;
 * false if out of memory) and `unmap_shadow_page(page)` (point it back at the zero page and free the page), then call
 * `populate(address, size)` when a region comes into use (vmalloc, memory hot-add) and `release(address, size)` when
 * it goes away. `shadow_pages()` gives the shadow range to map to the zero page at boot. Shadow writes skip bytes
 * that already hold the value, so unpoisoning memory on the zero page is harmless; poisoning it is not (populate
 * first). `Traits::shadow_page_size` defaults to 4096; `release` unmaps pages only if `shadow_offset` is a multiple
 * of it (otherwise it just poisons).
 *
 * ## Allocators
 *
 * Objects must start on an 8-byte boundary. On allocation call `on_alloc(address, requested, usable)`: the first
 * `requested` bytes become accessible and the rest of the block a redzone. On free, `on_free(address, usable)`
 * reports double and invalid frees (and returns false: do not free then) and poisons the block, so later accesses
 * are reported as use-after-free. Delaying reuse through a `kasan_quarantine` keeps freed memory poisoned for longer.
 * Page allocators use `poison(address, size, kasan_shadow::page_free)` and `unpoison(address, size)`.
 *
 * ## Also provided
 *
 * - The public annotation API, which C++ standard libraries call when built with ASan or KASAN: libc++'s `vector`,
 *   `string` and `deque`, and libstdc++'s `vector` with `_GLIBCXX_SANITIZE_VECTOR`, mark their unused capacity
 *   (`__sanitizer_annotate_contiguous_container`, the double-ended variant, and the `verify`/`find_bad_address`
 *   checks), so reading past `size()` reports `container-overflow`; `__asan_poison_memory_region`,
 *   `__asan_unpoison_memory_region`, `__asan_address_is_poisoned` and `__asan_region_is_poisoned` let pool and arena
 *   allocators mark memory (`use-after-poison`). These are declared without `noexcept` in the `<sanitizer/...>`
 * headers, so they are defined that way too.
 * - GCC's `-fsanitize=pointer-compare,pointer-subtract` (`__sanitizer_ptr_cmp`, `__sanitizer_ptr_sub`): pointers
 *   into different objects, judged by an inaccessible byte between them, report `invalid-pointer-pair`. Pairs more
 *   than `Traits::pointer_pair_limit` bytes apart (default 64 KiB) are not checked.
 * - GCC's `--param asan-use-after-return=1` links, but frames stay on the real stack
 *   (`__asan_option_detect_stack_use_after_return` is 0 and `__asan_stack_malloc_N` returns 0): use-after-return
 *   itself is not detected.
 *
 * ## Limits
 *
 * Bugs inside one granule's accessible prefix, and accesses that skip over a redzone into another live object,
 * are not detected (as in every shadow-based ASan). Stack frames are not described (kernels cannot walk the
 * compiler's frame descriptors cheaply); globals are, by name and size, from the descriptors the compiler registers
 * (up to `STRUCTO_KASAN_GLOBAL_TABLES` translation units, default 1024). Software tag-based and hardware tag-based
 * (MTE) KASAN modes are not supported.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <microfmt/microfmt.hpp>
#include <reloco/array.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <type_traits>
#include <utility>

#if defined(__clang__) || defined(__GNUC__)
#define STRUCTO_KASAN_NO_SANITIZE __attribute__((no_sanitize_address))
#else
#define STRUCTO_KASAN_NO_SANITIZE
#endif

#ifndef STRUCTO_KASAN_GLOBAL_TABLES
/** @brief How many `__asan_register_globals` calls (one per instrumented translation unit) are remembered for
 * describing global variables in reports; later ones still get their redzones, only not the description. */
#define STRUCTO_KASAN_GLOBAL_TABLES 1024
#endif

namespace structo::rt {

/** @brief Shadow granule: one shadow byte describes this many bytes. */
inline constexpr std::size_t kasan_granule = 8;

/** @brief Shadow byte values for inaccessible granules (the compiler's and Linux's encodings). */
namespace kasan_shadow {
inline constexpr std::uint8_t page_free = 0xFF;          ///< Freed page.
inline constexpr std::uint8_t page_redzone = 0xFE;       ///< Tail of a page allocation.
inline constexpr std::uint8_t heap_redzone = 0xFC;       ///< Redzone after a heap (slab) object.
inline constexpr std::uint8_t heap_free = 0xFB;          ///< Freed heap object.
inline constexpr std::uint8_t global_redzone = 0xF9;     ///< Redzone after a global (set by the runtime).
inline constexpr std::uint8_t use_after_scope = 0xF8;    ///< Local whose scope has ended (set by the compiler).
inline constexpr std::uint8_t stack_after_return = 0xF5; ///< Frame that returned (compiler, use-after-return).
inline constexpr std::uint8_t stack_right = 0xF3;        ///< Stack redzones (set by the compiler).
inline constexpr std::uint8_t stack_mid = 0xF2;
inline constexpr std::uint8_t stack_left = 0xF1;
inline constexpr std::uint8_t alloca_right = 0xCB; ///< Redzones around `alloca`/VLA blocks (set by the runtime).
inline constexpr std::uint8_t alloca_left = 0xCA;
inline constexpr std::uint8_t container_overflow = 0xFD; ///< Unused capacity of an annotated container.
inline constexpr std::uint8_t user_poisoned = 0xF7;      ///< `__asan_poison_memory_region` (ASan's value).
} // namespace kasan_shadow

/** @brief What kind of bug a report describes. */
enum class kasan_bug : std::uint8_t {
  out_of_bounds,          ///< Inaccessible memory with an unknown or partial-granule shadow.
  heap_out_of_bounds,     ///< Heap or page redzone ("slab-out-of-bounds").
  global_out_of_bounds,   ///< Redzone after a global.
  stack_out_of_bounds,    ///< Stack redzone.
  alloca_out_of_bounds,   ///< Redzone around an `alloca`/VLA.
  use_after_free,         ///< Freed heap object or page.
  use_after_scope,        ///< Local after its scope ended.
  stack_use_after_return, ///< Frame after it returned.
  null_ptr_deref,         ///< Address in the first page.
  wild_memory_access,     ///< The access wraps around the address space.
  double_free,            ///< `on_free` of an already freed object.
  invalid_free,           ///< `on_free` of a pointer that is not the start of a live object.
  container_overflow,     ///< Unused capacity of an annotated container (`vector`, `string`, `deque`).
  use_after_poison,       ///< Memory poisoned with `__asan_poison_memory_region`.
  invalid_pointer_pair,   ///< Compared or subtracted pointers into different objects (GCC `-fsanitize=pointer-*`).
};

/** @brief Linux KASAN's name for @p bug, e.g. `"slab-out-of-bounds"`. */
[[nodiscard]] constexpr const char *kasan_bug_name(kasan_bug bug) noexcept {
  switch (bug) {
  case kasan_bug::out_of_bounds:
    return "out-of-bounds";
  case kasan_bug::heap_out_of_bounds:
    return "slab-out-of-bounds";
  case kasan_bug::global_out_of_bounds:
    return "global-out-of-bounds";
  case kasan_bug::stack_out_of_bounds:
    return "stack-out-of-bounds";
  case kasan_bug::alloca_out_of_bounds:
    return "alloca-out-of-bounds";
  case kasan_bug::use_after_free:
    return "use-after-free";
  case kasan_bug::use_after_scope:
    return "use-after-scope";
  case kasan_bug::stack_use_after_return:
    return "stack-use-after-return";
  case kasan_bug::null_ptr_deref:
    return "null-ptr-deref";
  case kasan_bug::wild_memory_access:
    return "wild-memory-access";
  case kasan_bug::double_free:
    return "double-free";
  case kasan_bug::invalid_free:
    return "invalid-free";
  case kasan_bug::container_overflow:
    return "container-overflow";
  case kasan_bug::use_after_poison:
    return "use-after-poison";
  case kasan_bug::invalid_pointer_pair:
    return "invalid-pointer-pair";
  }
  return "unknown-crash";
}

/** @brief The bug kind a shadow byte (of the first bad granule) stands for. */
[[nodiscard]] constexpr kasan_bug kasan_bug_from_shadow(std::uint8_t shadow) noexcept {
  switch (shadow) {
  case kasan_shadow::page_redzone:
  case kasan_shadow::heap_redzone:
    return kasan_bug::heap_out_of_bounds;
  case kasan_shadow::page_free:
  case kasan_shadow::heap_free:
    return kasan_bug::use_after_free;
  case kasan_shadow::global_redzone:
    return kasan_bug::global_out_of_bounds;
  case kasan_shadow::use_after_scope:
    return kasan_bug::use_after_scope;
  case kasan_shadow::stack_after_return:
    return kasan_bug::stack_use_after_return;
  case kasan_shadow::stack_left:
  case kasan_shadow::stack_mid:
  case kasan_shadow::stack_right:
    return kasan_bug::stack_out_of_bounds;
  case kasan_shadow::alloca_left:
  case kasan_shadow::alloca_right:
    return kasan_bug::alloca_out_of_bounds;
  case kasan_shadow::container_overflow:
    return kasan_bug::container_overflow;
  case kasan_shadow::user_poisoned:
    return kasan_bug::use_after_poison;
  default:
    return kasan_bug::out_of_bounds;
  }
}

/** @brief A global variable, as described by the compiler. */
struct kasan_global_info {
  reloco::string_view name{};   ///< Source name (Clang and GCC both give it).
  reloco::string_view module{}; ///< Translation unit.
  reloco::string_view file{};   ///< Defining file (GCC only; else empty).
  std::uint32_t line{0};
  std::uintptr_t address{0};
  std::size_t size{0};
};

/** @brief Shadow rows captured around the bad address: 5 rows of 16 shadow bytes (128 bytes of memory each). */
inline constexpr std::size_t kasan_dump_rows = 5;
inline constexpr std::size_t kasan_dump_row_bytes = 16;

/**
 * @brief One finding, as handed to `Traits::report` / `Traits::halt`. It carries a copy of the surrounding shadow,
 * so formatting it needs no access to the shadow.
 */
struct kasan_report {
  kasan_bug bug{kasan_bug::out_of_bounds};
  bool is_write{false};
  bool is_free{false};              ///< Reported by `on_free` (double or invalid free).
  bool fatal{false};                ///< Will be followed by `halt()`.
  std::uintptr_t address{0};        ///< Start of the access (or the freed pointer).
  std::size_t size{0};              ///< Bytes accessed.
  std::uintptr_t first_bad{0};      ///< First inaccessible byte.
  std::uintptr_t other_address{0};  ///< `invalid_pointer_pair`: the second pointer (`address` is the first).
  std::uintptr_t return_address{0}; ///< Caller of the check: the instrumented code.
  std::uint8_t shadow{0};           ///< Shadow byte that decided the bug kind.
  bool has_global{false};
  kasan_global_info global{};     ///< The global the bad address belongs to, if `has_global`.
  std::uintptr_t dump_address{0}; ///< Memory address the first dumped row describes.
  std::uint8_t dump_valid{0};     ///< Bit i: row i was captured.
  reloco::array<std::uint8_t, kasan_dump_rows * kasan_dump_row_bytes> dump{};
};

/** @brief A range of shadow memory, `[begin, end)`, aligned to shadow pages. */
struct kasan_shadow_range {
  std::uintptr_t begin{0};
  std::uintptr_t end{0};
  [[nodiscard]] constexpr bool empty() const noexcept { return begin >= end; }
};

namespace detail {

/** @brief Compiler ABI: per-global descriptor passed to `__asan_register_globals` (8 pointer-sized fields). */
struct asan_global_location {
  const char *filename;
  int line;
  int column;
};

struct asan_global {
  std::uintptr_t beg;
  std::uintptr_t size;
  std::uintptr_t size_with_redzone;
  const char *name;
  const char *module_name;
  std::uintptr_t has_dynamic_init;
  const asan_global_location *location; ///< GCC: source location; Clang: null.
  std::uintptr_t odr_indicator;
};

template <typename T, typename = void> struct kasan_has_enabled : std::false_type {};
template <typename T>
struct kasan_has_enabled<T, std::void_t<decltype(static_cast<bool>(T::enabled()))>> : std::true_type {};

template <typename T, typename = void> struct kasan_has_shadow_fn : std::false_type {};
template <typename T>
struct kasan_has_shadow_fn<T, std::void_t<decltype(static_cast<bool>(T::has_shadow(std::uintptr_t{}, std::size_t{})))>>
    : std::true_type {};

template <typename T, typename = void> struct kasan_has_halt : std::false_type {};
template <typename T>
struct kasan_has_halt<T, std::void_t<decltype(T::halt(std::declval<const kasan_report &>()))>> : std::true_type {};

template <typename T, typename = void> struct kasan_has_shadow_mapping : std::false_type {};
template <typename T>
struct kasan_has_shadow_mapping<T, std::void_t<decltype(static_cast<bool>(T::map_shadow_page(std::uintptr_t{}))),
                                               decltype(T::unmap_shadow_page(std::uintptr_t{}))>> : std::true_type {};

template <typename T, typename = void> struct kasan_shadow_page_size : std::integral_constant<std::size_t, 4096> {};
template <typename T>
struct kasan_shadow_page_size<T, std::void_t<decltype(T::shadow_page_size)>>
    : std::integral_constant<std::size_t, T::shadow_page_size> {};

template <typename T, typename = void> struct kasan_has_pointer_pair_limit : std::false_type {};
template <typename T>
struct kasan_has_pointer_pair_limit<T, std::void_t<decltype(std::size_t{T::pointer_pair_limit})>> : std::true_type {};

template <typename T, typename = void> struct kasan_multi_shot : std::false_type {};
template <typename T>
struct kasan_multi_shot<T, std::void_t<decltype(T::multi_shot)>> : std::integral_constant<bool, T::multi_shot> {};

/** @brief Registered global descriptor tables, for describing globals in reports. */
template <typename Traits> struct kasan_globals {
  struct table {
    std::atomic<const asan_global *> globals{nullptr};
    std::atomic<std::size_t> count{0};
  };
  static inline std::atomic<std::size_t> used{0};
  static inline reloco::array<table, STRUCTO_KASAN_GLOBAL_TABLES> tables{};
};

} // namespace detail

/**
 * @brief The KASAN runtime: compiler entry points (via `STRUCTO_KASAN_RUNTIME`), the shadow update calls allocators
 * make, and reporting. All members are static; see the file documentation for `Traits`.
 */
template <typename Traits> class kasan_runtime {
public:
  /** @brief Shadow byte address for @p address. */
  [[nodiscard]] static constexpr std::uintptr_t shadow_address(std::uintptr_t address) noexcept {
    return (address >> 3) + static_cast<std::uintptr_t>(Traits::shadow_offset);
  }

  /** @brief Whether checks and shadow updates run now (`Traits::enabled()`, default always). */
  STRUCTO_KASAN_NO_SANITIZE [[nodiscard]] static bool active() noexcept {
    if constexpr (detail::kasan_has_enabled<Traits>::value) {
      return static_cast<bool>(Traits::enabled());
    } else {
      return true;
    }
  }

  /** @brief Whether @p address .. +@p size has shadow (`Traits::has_shadow`, default always). */
  STRUCTO_KASAN_NO_SANITIZE [[nodiscard]] static bool tracked(std::uintptr_t address, std::size_t size) noexcept {
    if constexpr (detail::kasan_has_shadow_fn<Traits>::value) {
      return static_cast<bool>(Traits::has_shadow(address, size));
    } else {
      static_cast<void>(address);
      static_cast<void>(size);
      return true;
    }
  }

  /** @brief Reads the shadow byte of @p address (which must be tracked). */
  STRUCTO_KASAN_NO_SANITIZE [[nodiscard]] static std::uint8_t shadow_of(std::uintptr_t address) noexcept {
    RELOCO_UNSAFE(
        "shadow_address() maps a tracked address into the shadow region Traits keeps mapped for the whole run") {
      return *reinterpret_cast<const volatile std::uint8_t *>(shadow_address(address));
    }
  }

  /** @brief Sets the shadow of `[address, address + size)`, rounded out to granules, to @p value. */
  STRUCTO_KASAN_NO_SANITIZE static void poison(std::uintptr_t address, std::size_t size, std::uint8_t value) noexcept {
    if (size == 0 || !active() || !tracked(address, size)) {
      return;
    }
    poison_raw(address, size, value);
  }

  /**
   * @brief Makes `[address, address + size)` accessible: whole granules get 0 and a trailing partial granule the
   * count of its accessible bytes. @p address should be granule-aligned.
   */
  STRUCTO_KASAN_NO_SANITIZE static void unpoison(std::uintptr_t address, std::size_t size) noexcept {
    if (size == 0 || !active() || !tracked(address, size)) {
      return;
    }
    unpoison_raw(address, size);
  }

  /** @brief A heap object of @p requested bytes was allocated in a block of @p usable bytes at @p address. */
  STRUCTO_KASAN_NO_SANITIZE static void on_alloc(std::uintptr_t address, std::size_t requested, std::size_t usable,
                                                 std::uint8_t redzone = kasan_shadow::heap_redzone) noexcept {
    unpoison(address, requested);
    const std::size_t rounded = reloco::saturating_next_multiple_of<std::size_t>(requested, kasan_granule);
    if (usable > rounded) {
      poison(address + rounded, usable - rounded, redzone);
    }
  }

  /**
   * @brief The object at @p address (block of @p usable bytes) is being freed. Returns false after reporting a
   * double or invalid free: the caller must not free it then. Otherwise poisons the block with @p freed.
   */
  STRUCTO_KASAN_NO_SANITIZE [[nodiscard]] static bool on_free(std::uintptr_t address, std::size_t usable,
                                                              std::uint8_t freed = kasan_shadow::heap_free,
                                                              std::uintptr_t return_address = 0) noexcept {
    if (!active() || !tracked(address, usable == 0 ? 1 : usable)) {
      return true;
    }
    if (return_address == 0) {
      return_address = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    }
    const bool aligned = (address % kasan_granule) == 0;
    const std::uint8_t shadow = shadow_of(address);
    if (!aligned || shadow >= kasan_granule) {
      const bool twice = aligned && (shadow == kasan_shadow::heap_free || shadow == kasan_shadow::page_free);
      kasan_report r = make_report(twice ? kasan_bug::double_free : kasan_bug::invalid_free, address, 0, false, address,
                                   return_address, false);
      r.is_free = true;
      deliver(r);
      return false;
    }
    poison(address, usable, freed);
    return true;
  }

  /**
   * @brief Checks an access the compiler did not check itself (e.g. from the kernel's own `memcpy`). Returns true
   * if it is fine; otherwise reports and returns false (or halts, with @p fatal).
   */
  STRUCTO_KASAN_NO_SANITIZE static bool check(std::uintptr_t address, std::size_t size, bool is_write,
                                              std::uintptr_t return_address, bool fatal = false) noexcept {
    if (size == 0 || !active()) {
      return true;
    }
    if (address + size < address) {
      deliver(make_report(kasan_bug::wild_memory_access, address, size, is_write, address, return_address, fatal));
      return false;
    }
    if (address < null_page) {
      deliver(make_report(kasan_bug::null_ptr_deref, address, size, is_write, address, return_address, fatal));
      return false;
    }
    if (!tracked(address, size)) {
      return true;
    }
    std::uintptr_t bad = 0;
    if (!find_bad(address, size, bad)) {
      return true;
    }
    deliver(make_report(classify(bad), address, size, is_write, bad, return_address, fatal));
    return false;
  }

  /** @brief Reports an access inline instrumentation already found bad (`__asan_report_*`). */
  STRUCTO_KASAN_NO_SANITIZE static void report_access(std::uintptr_t address, std::size_t size, bool is_write,
                                                      std::uintptr_t return_address, bool fatal) noexcept {
    if (!active()) {
      if (fatal) {
        halt_without_report(address, size, is_write, return_address);
      }
      return;
    }
    if (address < null_page || !tracked(address, size == 0 ? 1 : size)) {
      deliver(make_report(address < null_page ? kasan_bug::null_ptr_deref : kasan_bug::wild_memory_access, address,
                          size, is_write, address, return_address, fatal));
      return;
    }
    std::uintptr_t bad = address;
    if (!find_bad(address, size == 0 ? 1 : size, bad)) {
      bad = address;
    }
    deliver(make_report(classify(bad), address, size, is_write, bad, return_address, fatal));
  }

  /** @brief `__asan_register_globals`: poisons each global's trailing redzone and remembers the descriptors.
   * Unsafe: the table is the compiler's, and is kept (by address) for the reports. */
  RELOCO_UNSAFE("globals points to count descriptors that live until unregister_globals is called with them")
  STRUCTO_KASAN_NO_SANITIZE static void register_globals(const detail::asan_global *globals,
                                                         std::size_t count) noexcept {
    reloco::span<const detail::asan_global> all;
    RELOCO_UNSAFE("the compiler passes count descriptors at globals") {
      all = reloco::span<const detail::asan_global>(globals, count);
    }
    for (const detail::asan_global &g : all) {
      const std::uintptr_t rounded =
          reloco::saturating_next_multiple_of<std::uintptr_t>(reloco::saturating_sum(g.beg, g.size), kasan_granule);
      unpoison(g.beg, g.size);
      if (reloco::saturating_sum(g.beg, g.size_with_redzone) > rounded) {
        poison(rounded, static_cast<std::size_t>(g.beg + g.size_with_redzone - rounded), kasan_shadow::global_redzone);
      }
    }
    using tables = detail::kasan_globals<Traits>;
    const std::size_t slot = tables::used.fetch_add(1, std::memory_order_relaxed);
    if (slot < tables::tables.size()) {
      tables::tables[slot].count.store(count, std::memory_order_relaxed);
      tables::tables[slot].globals.store(globals, std::memory_order_release);
    }
  }

  /** @brief `__asan_unregister_globals` (module unload): forgets the descriptors; the memory goes with the module. */
  STRUCTO_KASAN_NO_SANITIZE static void unregister_globals(const detail::asan_global *globals,
                                                           std::size_t count) noexcept {
    static_cast<void>(count);
    using tables = detail::kasan_globals<Traits>;
    const std::size_t used = tables::used.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < used && i < tables::tables.size(); ++i) {
      const detail::asan_global *expected = globals;
      tables::tables[i].globals.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    }
  }

  /** @brief `__asan_alloca_poison`: redzones around an `alloca`/VLA block of @p size bytes at @p address. */
  STRUCTO_KASAN_NO_SANITIZE static void alloca_poison(std::uintptr_t address, std::size_t size) noexcept {
    constexpr std::size_t redzone = 32;
    const std::size_t rounded_up = reloco::saturating_next_multiple_of<std::size_t>(size, kasan_granule);
    const std::size_t rounded_down = size & ~(kasan_granule - 1);
    const std::size_t padding = reloco::saturating_next_multiple_of(size, redzone) - rounded_up;
    unpoison(address + rounded_down, size - rounded_down);
    poison(address - redzone, redzone, kasan_shadow::alloca_left);
    poison(address + rounded_up, padding + redzone, kasan_shadow::alloca_right);
  }

  /** @brief `__asan_allocas_unpoison`: the frame's `alloca` area `[top, bottom)` is going away. */
  STRUCTO_KASAN_NO_SANITIZE static void allocas_unpoison(std::uintptr_t top, std::uintptr_t bottom) noexcept {
    if (top == 0 || top > bottom) {
      return;
    }
    unpoison(top, static_cast<std::size_t>(bottom - top));
  }

  /** @brief `__asan_set_shadow_XX`: the compiler hands a *shadow* address. */
  STRUCTO_KASAN_NO_SANITIZE static void set_shadow_range(std::uintptr_t shadow, std::size_t size,
                                                         std::uint8_t value) noexcept {
    if (active()) {
      fill_shadow(shadow, size, value);
    }
  }

  /**
   * @brief `__asan_poison_memory_region`: makes `[address, address + size)` inaccessible (`use-after-poison`).
   * As in ASan, a partial granule can only lose its tail: bytes in the middle of an accessible granule stay
   * accessible, and the first granule keeps its bytes before @p address.
   */
  STRUCTO_KASAN_NO_SANITIZE static void poison_region(std::uintptr_t address, std::size_t size) noexcept {
    if (size == 0 || !active() || !tracked(address, size)) {
      return;
    }
    const std::uintptr_t end = reloco::saturating_sum(address, size);
    std::uintptr_t first = address & ~granule_mask;
    const std::uintptr_t last = end & ~granule_mask;
    const auto begin_offset = static_cast<std::uint8_t>(address - first);
    const auto end_offset = static_cast<std::uint8_t>(end - last);
    if (first == last) {
      const auto value = static_cast<std::int8_t>(shadow_of(first));
      if (value > 0 && value <= end_offset) { // the tail after `end` is already inaccessible
        set_shadow(shadow_address(first), begin_offset > 0
                                              ? static_cast<std::uint8_t>(value < begin_offset ? value : begin_offset)
                                              : kasan_shadow::user_poisoned);
      }
      return;
    }
    if (begin_offset > 0) {
      const auto value = static_cast<std::int8_t>(shadow_of(first));
      set_shadow(shadow_address(first),
                 value == 0 || value > begin_offset ? begin_offset : static_cast<std::uint8_t>(value));
      first += kasan_granule;
    }
    fill_shadow(shadow_address(first), static_cast<std::size_t>((last - first) / kasan_granule),
                kasan_shadow::user_poisoned);
    const auto end_value = static_cast<std::int8_t>(shadow_of(last));
    if (end_offset > 0 && end_value > 0 && end_value <= end_offset) {
      set_shadow(shadow_address(last), kasan_shadow::user_poisoned);
    }
  }

  /**
   * @brief `__asan_unpoison_memory_region`: makes `[address, address + size)` accessible. A trailing partial
   * granule becomes accessible up to the end of the range (or stays as accessible as it was).
   */
  STRUCTO_KASAN_NO_SANITIZE static void unpoison_region(std::uintptr_t address, std::size_t size) noexcept {
    if (size == 0 || !active() || !tracked(address, size)) {
      return;
    }
    const std::uintptr_t end = reloco::saturating_sum(address, size);
    const std::uintptr_t first = address & ~granule_mask;
    const std::uintptr_t last = end & ~granule_mask;
    const auto end_offset = static_cast<std::int8_t>(end - last);
    if (first == last) {
      const auto value = static_cast<std::int8_t>(shadow_of(first));
      if (value != 0) {
        set_shadow(shadow_address(first), static_cast<std::uint8_t>(value > end_offset ? value : end_offset));
      }
      return;
    }
    fill_shadow(shadow_address(first), static_cast<std::size_t>((last - first) / kasan_granule), 0);
    const auto end_value = static_cast<std::int8_t>(shadow_of(last));
    if (end_offset > 0 && end_value != 0) {
      set_shadow(shadow_address(last), static_cast<std::uint8_t>(end_value > end_offset ? end_value : end_offset));
    }
  }

  /** @brief Whether the byte at @p address is inaccessible (`__asan_address_is_poisoned`). */
  STRUCTO_KASAN_NO_SANITIZE [[nodiscard]] static bool address_is_poisoned(std::uintptr_t address) noexcept {
    std::uintptr_t bad = 0;
    return active() && tracked(address, 1) && find_bad(address, 1, bad);
  }

  /** @brief First inaccessible byte of `[address, address + size)`, or 0 (`__asan_region_is_poisoned`). */
  STRUCTO_KASAN_NO_SANITIZE [[nodiscard]] static std::uintptr_t region_is_poisoned(std::uintptr_t address,
                                                                                   std::size_t size) noexcept {
    std::uintptr_t bad = 0;
    if (size == 0 || !active() || !tracked(address, size) || !find_bad(address, size, bad)) {
      return 0;
    }
    return bad;
  }

  /**
   * @brief `__sanitizer_annotate_double_ended_contiguous_container`: in storage `[storage_begin, storage_end)`
   * the live elements moved from `[old_begin, old_end)` to `[new_begin, new_end)`; the rest becomes
   * `container-overflow`. Only granules around the moved boundaries are rewritten, so a `push_back` costs O(1).
   * Shadow can only describe accessible prefixes, so a granule holding the first live element is accessible from
   * its start (a few bytes before the container's beginning go unchecked), and a last granule shared with data
   * after the storage is left alone if that data is accessible. Invalid arguments are ignored.
   */
  STRUCTO_KASAN_NO_SANITIZE static void annotate_container(std::uintptr_t storage_begin, std::uintptr_t storage_end,
                                                           std::uintptr_t old_begin, std::uintptr_t old_end,
                                                           std::uintptr_t new_begin, std::uintptr_t new_end) noexcept {
    if (!container_bounds_valid(storage_begin, old_begin, old_end, storage_end) ||
        !container_bounds_valid(storage_begin, new_begin, new_end, storage_end) || !active() ||
        !tracked(storage_begin, static_cast<std::size_t>(storage_end - storage_begin))) {
      return;
    }
    const auto touch = [&](std::uintptr_t a, std::uintptr_t b) noexcept {
      const std::uintptr_t lo = a < b ? a : b;
      const std::uintptr_t hi = a < b ? b : a;
      for (std::uintptr_t g = lo & ~granule_mask; g < hi; g += kasan_granule) {
        std::uint8_t value = 0;
        if (container_granule(g, storage_begin, storage_end, new_begin, new_end, value)) {
          set_shadow(shadow_address(g), value);
        }
      }
    };
    touch(old_begin, new_begin);
    touch(old_end, new_end);
  }

  /**
   * @brief First byte of storage `[storage_begin, storage_end)` whose accessibility differs from what
   * `annotate_container` would give live elements `[begin, end)`, or 0 if it matches
   * (`__sanitizer_double_ended_contiguous_container_find_bad_address`).
   */
  STRUCTO_KASAN_NO_SANITIZE [[nodiscard]] static std::uintptr_t
  container_mismatch(std::uintptr_t storage_begin, std::uintptr_t begin, std::uintptr_t end,
                     std::uintptr_t storage_end) noexcept {
    if (!container_bounds_valid(storage_begin, begin, end, storage_end) || !active() ||
        !tracked(storage_begin, static_cast<std::size_t>(storage_end - storage_begin))) {
      return 0;
    }
    for (std::uintptr_t g = storage_begin & ~granule_mask; g < storage_end; g += kasan_granule) {
      std::uint8_t expected = 0;
      if (!container_granule(g, storage_begin, storage_end, begin, end, expected)) {
        continue; // shared with accessible data after the storage: never annotated
      }
      const std::uint8_t actual = accessible_prefix(shadow_of(g));
      const std::uint8_t want = accessible_prefix(expected);
      if (actual != want) {
        const std::uintptr_t bad = reloco::saturating_sum(g, actual < want ? actual : want);
        return bad > storage_begin ? bad : storage_begin;
      }
    }
    return 0;
  }

  /**
   * @brief GCC's `__sanitizer_ptr_cmp`/`__sanitizer_ptr_sub`: reports if @p a and @p b point into different
   * objects, judged by an inaccessible byte between them. Pointers more than `Traits::pointer_pair_limit` bytes
   * apart (default 64 KiB), null, equal or untracked pointers are not checked.
   */
  STRUCTO_KASAN_NO_SANITIZE static void check_pointer_pair(std::uintptr_t a, std::uintptr_t b,
                                                           std::uintptr_t return_address) noexcept {
    if (a == b || a == 0 || b == 0 || !active()) {
      return;
    }
    const std::uintptr_t lo = a < b ? a : b;
    const std::size_t distance = static_cast<std::size_t>((a < b ? b : a) - lo);
    if (distance > pointer_pair_limit() || !tracked(lo, distance)) {
      return;
    }
    std::uintptr_t bad = 0;
    if (!find_bad(lo, distance, bad)) {
      return;
    }
    kasan_report r = make_report(kasan_bug::invalid_pointer_pair, a, 0, false, bad, return_address, false);
    r.other_address = b;
    deliver(r);
  }

  /** @brief Shadow page size (`Traits::shadow_page_size`, default 4096). */
  static constexpr std::size_t shadow_page_size = detail::kasan_shadow_page_size<Traits>::value;
  static_assert(shadow_page_size != 0 && (shadow_page_size & (shadow_page_size - 1)) == 0,
                "Traits::shadow_page_size must be a power of two");

  /**
   * @brief The shadow pages describing any byte of `[address, address + size)`: what must be mapped (e.g. to the
   * zero page at boot) before such memory is checked.
   */
  [[nodiscard]] static constexpr kasan_shadow_range shadow_pages(std::uintptr_t address, std::size_t size) noexcept {
    if (size == 0) {
      return {};
    }
    const std::uintptr_t page_mask = shadow_page_size - 1;
    const std::uintptr_t first = shadow_address(address) & ~page_mask;
    const std::uintptr_t last = shadow_address(address + size - 1) & ~page_mask;
    return {first, last + shadow_page_size};
  }

  /**
   * @brief The shadow pages describing only bytes of `[address, address + size)`: what `release` may hand back,
   * because no memory outside the range shares them.
   */
  [[nodiscard]] static constexpr kasan_shadow_range exclusive_shadow_pages(std::uintptr_t address,
                                                                           std::size_t size) noexcept {
    const std::uintptr_t page_mask = shadow_page_size - 1;
    const std::uintptr_t memory_per_page = shadow_page_size * kasan_granule;
    const std::uintptr_t begin = reloco::saturating_next_multiple_of(address, memory_per_page);
    const std::uintptr_t end = (address + size) & ~(memory_per_page - 1);
    // Page-aligned memory maps to page-aligned shadow only if the offset is page-aligned too.
    if (size == 0 || begin >= end || begin < address ||
        (static_cast<std::uintptr_t>(Traits::shadow_offset) & page_mask) != 0) {
      return {};
    }
    return {shadow_address(begin) & ~page_mask, shadow_address(end) & ~page_mask};
  }

  /**
   * @brief Gives `[address, address + size)` real shadow, then sets that shadow to @p fill (0: accessible).
   *
   * Calls `Traits::map_shadow_page(page)` for each shadow page of the range; it must back the page with a zeroed,
   * writable page unless it already has one (two CPUs populating neighbours may ask for the same page), and return
   * false if it cannot. Shadow outside the range keeps its meaning, since fresh pages start out zero. Returns false
   * if a page could not be mapped; pages mapped before that stay mapped. Works whether or not `enabled()` is true yet.
   */
  STRUCTO_KASAN_NO_SANITIZE [[nodiscard]] static bool populate(std::uintptr_t address, std::size_t size,
                                                               std::uint8_t fill = 0) noexcept {
    static_assert(detail::kasan_has_shadow_mapping<Traits>::value,
                  "populate() needs Traits::map_shadow_page and Traits::unmap_shadow_page");
    if (size == 0) {
      return true;
    }
    if (!tracked(address, size)) {
      return false;
    }
    const kasan_shadow_range pages = shadow_pages(address, size);
    for (std::uintptr_t page = pages.begin; page < pages.end; page += shadow_page_size) {
      if (!static_cast<bool>(Traits::map_shadow_page(page))) {
        return false;
      }
    }
    if (fill == 0) {
      unpoison_raw(address, size);
    } else {
      poison_raw(address, size, fill);
    }
    return true;
  }

  /**
   * @brief `[address, address + size)` goes away (vmalloc area freed, memory hot-removed): shadow pages that only
   * describe this range go back to the zero page through `Traits::unmap_shadow_page(page)`; the range's part of
   * shared edge pages is set to @p freed. The released range then reads as accessible, so it should itself be
   * unmapped (accesses fault) or populated again before reuse.
   */
  STRUCTO_KASAN_NO_SANITIZE static void release(std::uintptr_t address, std::size_t size,
                                                std::uint8_t freed = kasan_shadow::page_free) noexcept {
    static_assert(detail::kasan_has_shadow_mapping<Traits>::value,
                  "release() needs Traits::map_shadow_page and Traits::unmap_shadow_page");
    if (size == 0 || !tracked(address, size)) {
      return;
    }
    const kasan_shadow_range exclusive = exclusive_shadow_pages(address, size);
    if (exclusive.empty()) {
      poison_raw(address, size, freed);
      return;
    }
    const std::uintptr_t memory_per_page = shadow_page_size * kasan_granule;
    const std::uintptr_t inner_begin = (exclusive.begin - static_cast<std::uintptr_t>(Traits::shadow_offset)) << 3;
    const std::uintptr_t inner_end =
        reloco::saturating_sum(inner_begin, (exclusive.end - exclusive.begin) / shadow_page_size * memory_per_page);
    if (inner_begin > address) {
      poison_raw(address, static_cast<std::size_t>(inner_begin - address), freed);
    }
    if (reloco::saturating_sum(address, size) > inner_end) {
      poison_raw(inner_end, static_cast<std::size_t>(address + size - inner_end), freed);
    }
    for (std::uintptr_t page = exclusive.begin; page < exclusive.end; page += shadow_page_size) {
      Traits::unmap_shadow_page(page);
    }
  }

  /**
   * @brief Allows the next report after the first (without `Traits::multi_shot`, only the first bug is reported,
   * as in Linux; later ones are usually consequences of it).
   */
  static void rearm() noexcept { reported().store(false, std::memory_order_relaxed); }

  /** @brief The registered global containing @p address (its object or its redzone), if any. */
  STRUCTO_KASAN_NO_SANITIZE [[nodiscard]] static bool find_global(std::uintptr_t address,
                                                                  kasan_global_info &out) noexcept {
    using tables = detail::kasan_globals<Traits>;
    const std::size_t used = tables::used.load(std::memory_order_relaxed);
    for (std::size_t t = 0; t < used && t < tables::tables.size(); ++t) {
      const detail::asan_global *globals = tables::tables[t].globals.load(std::memory_order_acquire);
      if (globals == nullptr) {
        continue;
      }
      const std::size_t count = tables::tables[t].count.load(std::memory_order_relaxed);
      RELOCO_UNSAFE("register_globals stored this table of count descriptors (the compiler's, with their C strings "
                    "and locations), which lives until it is unregistered") {
        for (const detail::asan_global &g : reloco::span<const detail::asan_global>(globals, count)) {
          if (address >= g.beg && address - g.beg < g.size_with_redzone) {
            out = kasan_global_info{c_text(g.name),
                                    c_text(g.module_name),
                                    g.location != nullptr ? c_text(g.location->filename) : reloco::string_view{},
                                    g.location != nullptr ? static_cast<std::uint32_t>(g.location->line) : 0U,
                                    g.beg,
                                    static_cast<std::size_t>(g.size)};
            return true;
          }
        }
      }
    }
    return false;
  }

private:
  // A descriptor's C string (or nothing for null).
  RELOCO_UNSAFE("text is null or a NUL-terminated string that outlives the view")
  [[nodiscard]] static reloco::string_view c_text(const char *text) noexcept {
    RELOCO_UNSAFE("the caller passes a NUL-terminated string, which the view borrows") {
      return text != nullptr ? reloco::string_view(text) : reloco::string_view{};
    }
  }

  static constexpr std::uintptr_t null_page = 4096;
  static constexpr std::uintptr_t granule_mask = kasan_granule - 1;

  static constexpr std::size_t pointer_pair_limit() noexcept {
    if constexpr (detail::kasan_has_pointer_pair_limit<Traits>::value) {
      return Traits::pointer_pair_limit;
    } else {
      return std::size_t{64} * 1024;
    }
  }

  [[nodiscard]] static constexpr bool container_bounds_valid(std::uintptr_t storage_begin, std::uintptr_t begin,
                                                             std::uintptr_t end, std::uintptr_t storage_end) noexcept {
    return storage_begin <= begin && begin <= end && end <= storage_end;
  }

  /** @brief Accessible bytes at the start of a granule with shadow @p s. */
  [[nodiscard]] static constexpr std::uint8_t accessible_prefix(std::uint8_t s) noexcept {
    return s == 0 ? static_cast<std::uint8_t>(kasan_granule) : (s < kasan_granule ? s : std::uint8_t{0});
  }

  /**
   * @brief Shadow for container granule @p g with live elements `[begin, end)` in `[storage_begin, storage_end)`;
   * false if the granule must be left alone (its bytes past `storage_end` belong to accessible data).
   */
  STRUCTO_KASAN_NO_SANITIZE static bool container_granule(std::uintptr_t g, std::uintptr_t storage_begin,
                                                          std::uintptr_t storage_end, std::uintptr_t begin,
                                                          std::uintptr_t end, std::uint8_t &value) noexcept {
    if (reloco::saturating_sum(g, kasan_granule) > storage_end && storage_end > g) {
      std::uintptr_t bad = 0;
      if (!find_bad(storage_end, 1, bad)) {
        return false;
      }
    }
    const std::uintptr_t lo = begin > g ? begin : g;
    const std::uintptr_t hi = end < reloco::saturating_sum(g, kasan_granule) ? end : g + kasan_granule;
    std::uintptr_t prefix = lo < hi ? hi - g : 0;
    if (g < storage_begin && storage_begin - g > prefix) {
      prefix = storage_begin - g; // bytes before the storage belong to someone else
    }
    value = prefix >= kasan_granule ? std::uint8_t{0}
            : prefix == 0           ? kasan_shadow::container_overflow
                                    : static_cast<std::uint8_t>(prefix);
    return true;
  }

  static std::atomic<bool> &reported() noexcept {
    static std::atomic<bool> flag{false};
    return flag;
  }
  static std::atomic<bool> &reporting() noexcept {
    static std::atomic<bool> flag{false};
    return flag;
  }

  /**
   * @brief Writes one shadow byte, skipping the store when it already holds @p value: unpoisoning memory whose
   * shadow is still the shared read-only zero page (see `populate`) then never writes to it.
   */
  STRUCTO_KASAN_NO_SANITIZE static void poison_raw(std::uintptr_t address, std::size_t size,
                                                   std::uint8_t value) noexcept {
    const std::uintptr_t first = address & ~granule_mask;
    const std::uintptr_t last = (address + size - 1) & ~granule_mask;
    fill_shadow(shadow_address(first), static_cast<std::size_t>((last - first) / kasan_granule + 1), value);
  }

  STRUCTO_KASAN_NO_SANITIZE static void unpoison_raw(std::uintptr_t address, std::size_t size) noexcept {
    const std::size_t whole = size / kasan_granule;
    fill_shadow(shadow_address(address), whole, 0);
    if (size % kasan_granule != 0) {
      set_shadow(shadow_address(address + whole * kasan_granule), static_cast<std::uint8_t>(size % kasan_granule));
    }
  }

  STRUCTO_KASAN_NO_SANITIZE static void set_shadow(std::uintptr_t shadow, std::uint8_t value) noexcept {
    RELOCO_UNSAFE("callers pass a shadow byte's address, from shadow_address(), inside the shadow region Traits "
                  "keeps mapped for the whole run") {
      volatile std::uint8_t *byte = reinterpret_cast<volatile std::uint8_t *>(shadow);
      if (*byte != value) {
        *byte = value;
      }
    }
  }

  /** @brief Byte by byte through volatile, so the compiler cannot turn it into a (possibly checked) `memset`. */
  STRUCTO_KASAN_NO_SANITIZE static void fill_shadow(std::uintptr_t shadow, std::size_t count,
                                                    std::uint8_t value) noexcept {
    for (std::size_t i = 0; i < count; ++i) {
      set_shadow(shadow + i, value);
    }
  }

  /** @brief Finds the first inaccessible byte of `[address, address + size)`. */
  STRUCTO_KASAN_NO_SANITIZE static bool find_bad(std::uintptr_t address, std::size_t size,
                                                 std::uintptr_t &bad) noexcept {
    const std::uintptr_t end = reloco::saturating_sum(address, size);
    std::uintptr_t at = address;
    while (at < end) {
      const std::uintptr_t granule = at & ~std::uintptr_t{kasan_granule - 1};
      const std::uint8_t s = shadow_of(granule);
      if (s != 0) {
        if (s >= kasan_granule) {
          bad = at;
          return true;
        }
        const std::uintptr_t granule_end =
            end < reloco::saturating_sum(granule, kasan_granule) ? end : granule + kasan_granule;
        if (granule_end - 1 - granule >= s) {
          const std::uintptr_t first_bad = granule + s;
          bad = first_bad > at ? first_bad : at;
          return true;
        }
      }
      at = granule + kasan_granule;
    }
    return false;
  }

  /** @brief Bug kind at @p bad: a partially accessible granule takes the kind of the granule after it (Linux). */
  STRUCTO_KASAN_NO_SANITIZE static kasan_bug classify(std::uintptr_t bad) noexcept {
    std::uint8_t s = shadow_of(bad);
    if (s > 0 && s < kasan_granule && tracked(bad + kasan_granule, 1)) {
      s = shadow_of(bad + kasan_granule);
    }
    return kasan_bug_from_shadow(s);
  }

  STRUCTO_KASAN_NO_SANITIZE static kasan_report make_report(kasan_bug bug, std::uintptr_t address, std::size_t size,
                                                            bool is_write, std::uintptr_t bad,
                                                            std::uintptr_t return_address, bool fatal) noexcept {
    kasan_report r;
    r.bug = bug;
    r.address = address;
    r.size = size;
    r.is_write = is_write;
    r.first_bad = bad;
    r.return_address = return_address;
    r.fatal = fatal;
    const bool shadowed = bug != kasan_bug::null_ptr_deref && bug != kasan_bug::wild_memory_access;
    if (!shadowed) {
      return r;
    }
    r.shadow = shadow_of(bad);
    if (bug == kasan_bug::global_out_of_bounds) {
      r.has_global = find_global(bad, r.global);
    }
    constexpr std::uintptr_t row = kasan_dump_row_bytes * kasan_granule;
    const std::uintptr_t bad_row = bad & ~(row - 1);
    r.dump_address = bad_row - (kasan_dump_rows / 2) * row;
    for (std::size_t i = 0; i < kasan_dump_rows; ++i) {
      const std::uintptr_t row_address = reloco::wrapping_add<std::uintptr_t>(r.dump_address, i * row);
      if (row_address + row < row_address || !tracked(row_address, row)) {
        continue;
      }
      r.dump_valid = static_cast<std::uint8_t>(r.dump_valid | (1U << i));
      for (std::size_t b = 0; b < kasan_dump_row_bytes; ++b) {
        r.dump[i * kasan_dump_row_bytes + b] = shadow_of(row_address + b * kasan_granule);
      }
    }
    return r;
  }

  [[noreturn]] STRUCTO_KASAN_NO_SANITIZE static void halt(const kasan_report &r) noexcept {
    if constexpr (detail::kasan_has_halt<Traits>::value) {
      Traits::halt(r);
    } else {
      static_cast<void>(r);
    }
    __builtin_trap();
  }

  [[noreturn]] STRUCTO_KASAN_NO_SANITIZE static void
  halt_without_report(std::uintptr_t address, std::size_t size, bool is_write, std::uintptr_t return_address) noexcept {
    kasan_report r;
    r.address = address;
    r.first_bad = address;
    r.size = size;
    r.is_write = is_write;
    r.return_address = return_address;
    r.fatal = true;
    halt(r);
  }

  /** @brief Reports @p r unless an earlier report (or one in progress) suppresses it; halts if fatal. */
  STRUCTO_KASAN_NO_SANITIZE static void deliver(const kasan_report &r) noexcept {
    bool expected = false;
    if (reporting().compare_exchange_strong(expected, true, std::memory_order_acquire)) {
      const bool first = !reported().exchange(true, std::memory_order_relaxed);
      if (first || detail::kasan_multi_shot<Traits>::value) {
        Traits::report(r);
      }
      reporting().store(false, std::memory_order_release);
    }
    if (r.fatal) {
      halt(r);
    }
  }
};

/**
 * @brief Delays the reuse of freed blocks so that use-after-free stays detectable for a while: freed blocks stay
 * poisoned in a FIFO of up to @p Capacity entries and `max_bytes` bytes, and are handed to the release callback
 * once they leave it. Not thread-safe: call it under the allocator's lock.
 */
template <std::size_t Capacity> class kasan_quarantine {
  static_assert(Capacity > 0, "kasan_quarantine needs room for at least one block");

public:
  struct entry {
    std::uintptr_t address{0};
    std::size_t size{0};
  };

  constexpr explicit kasan_quarantine(std::size_t max_bytes = ~std::size_t{0}) noexcept : max_bytes_(max_bytes) {}

  /** @brief Adds a freed block; calls `release(entry)` for each block that has to leave to make room. */
  template <typename Release> void push(entry e, Release &&release) noexcept {
    while (count_ == Capacity || (count_ != 0 && reloco::saturating_sum(bytes_, e.size) > max_bytes_)) {
      release(pop_oldest());
    }
    entries_[(head_ + count_) % Capacity] = e;
    ++count_;
    bytes_ += e.size;
  }

  /** @brief Releases every block (e.g. under memory pressure). */
  template <typename Release> void drain(Release &&release) noexcept {
    while (count_ != 0) {
      release(pop_oldest());
    }
  }

  [[nodiscard]] std::size_t size() const noexcept { return count_; }
  [[nodiscard]] std::size_t bytes() const noexcept { return bytes_; }

private:
  entry pop_oldest() noexcept {
    const entry e = entries_[head_];
    head_ = (head_ + 1) % Capacity;
    --count_;
    bytes_ -= e.size;
    return e;
  }

  reloco::array<entry, Capacity> entries_{};
  std::size_t head_{0};
  std::size_t count_{0};
  std::size_t bytes_{0};
  std::size_t max_bytes_;
};

} // namespace structo::rt

namespace microfmt {

/** @brief The multi-line Linux-style KASAN report (no trailing newline). */
template <> struct formatter<structo::rt::kasan_report> {
  constexpr void parse(format_parse_context &) noexcept {}

  STRUCTO_KASAN_NO_SANITIZE void format(const structo::rt::kasan_report &r, const sink &out) const noexcept {
    using structo::rt::kasan_dump_row_bytes;
    using structo::rt::kasan_dump_rows;
    using structo::rt::kasan_granule;
    microfmt::format_to(out, "BUG: KASAN: {} at pc {:#x}\n", structo::rt::kasan_bug_name(r.bug), r.return_address);
    if (r.is_free) {
      microfmt::format_to(out, "Free of addr {:#x}", r.address);
    } else if (r.bug == structo::rt::kasan_bug::invalid_pointer_pair) {
      microfmt::format_to(out, "Pointers {:#x} and {:#x} are in different objects (inaccessible byte at {:#x})",
                          r.address, r.other_address, r.first_bad);
    } else {
      microfmt::format_to(out, "{} of size {} at addr {:#x}", r.is_write ? "Write" : "Read", r.size, r.address);
    }
    if (r.has_global) {
      microfmt::format_to(out, "\nThe buggy address belongs to the variable {}+{:#x}/{:#x}",
                          r.global.name.empty() ? reloco::string_view("?") : r.global.name,
                          r.first_bad - r.global.address, r.global.size);
      if (!r.global.file.empty()) {
        microfmt::format_to(out, " ({}:{})", r.global.file, r.global.line);
      }
    }
    if (r.dump_valid == 0) {
      return;
    }
    out.write("\nMemory state around the buggy address:");
    constexpr std::uintptr_t row = kasan_dump_row_bytes * kasan_granule;
    constexpr int digits = static_cast<int>(sizeof(std::uintptr_t) * 2);
    for (std::size_t i = 0; i < kasan_dump_rows; ++i) {
      if ((r.dump_valid & (1U << i)) == 0) {
        continue;
      }
      const std::uintptr_t row_address = reloco::wrapping_add<std::uintptr_t>(r.dump_address, i * row);
      const bool here = r.first_bad >= row_address && r.first_bad - row_address < row;
      out.write(here ? "\n>0x" : "\n 0x");
      microfmt::detail::format_unsigned<microfmt::detail::radix::hex>(out, row_address, false, digits);
      out.put(':');
      for (std::size_t b = 0; b < kasan_dump_row_bytes; ++b) {
        microfmt::format_to(out, " {:02x}", r.dump[i * kasan_dump_row_bytes + b]);
      }
      if (here) {
        // Under the bad granule's byte: past the marker, "0x", the address, ':' and 3 columns per byte.
        const std::size_t column = 1 + 2 + static_cast<std::size_t>(digits) + 1 +
                                   3 * static_cast<std::size_t>((r.first_bad - row_address) / kasan_granule) + 1;
        out.put('\n');
        for (std::size_t c = 0; c < column; ++c) {
          out.put(' ');
        }
        out.put('^');
      }
    }
  }
};

} // namespace microfmt

#define STRUCTO_DETAIL_KASAN_RA() reinterpret_cast<std::uintptr_t>(__builtin_return_address(0))

// The compiler calls these (Rust's `unsafe extern "C" fn`), and code that annotates its own memory.
#define STRUCTO_DETAIL_KASAN_ENTRY                                                                                     \
  RELOCO_UNSAFE_ATTR("a compiler ABI symbol, defined once in the image")                                               \
  RELOCO_UNSAFE("the arguments name the caller's own memory")                                                          \
  STRUCTO_KASAN_NO_SANITIZE

#define STRUCTO_DETAIL_KASAN_SIZED(Traits, N)                                                                          \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_load##N##_noabort(std::uintptr_t a) noexcept {                                \
    ::structo::rt::kasan_runtime<Traits>::check(a, N, false, STRUCTO_DETAIL_KASAN_RA());                               \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_store##N##_noabort(std::uintptr_t a) noexcept {                               \
    ::structo::rt::kasan_runtime<Traits>::check(a, N, true, STRUCTO_DETAIL_KASAN_RA());                                \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_load##N(std::uintptr_t a) noexcept {                                          \
    ::structo::rt::kasan_runtime<Traits>::check(a, N, false, STRUCTO_DETAIL_KASAN_RA(), true);                         \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_store##N(std::uintptr_t a) noexcept {                                         \
    ::structo::rt::kasan_runtime<Traits>::check(a, N, true, STRUCTO_DETAIL_KASAN_RA(), true);                          \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_report_load##N##_noabort(std::uintptr_t a) noexcept {                         \
    ::structo::rt::kasan_runtime<Traits>::report_access(a, N, false, STRUCTO_DETAIL_KASAN_RA(), false);                \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_report_store##N##_noabort(std::uintptr_t a) noexcept {                        \
    ::structo::rt::kasan_runtime<Traits>::report_access(a, N, true, STRUCTO_DETAIL_KASAN_RA(), false);                 \
  }                                                                                                                    \
  [[noreturn]] STRUCTO_DETAIL_KASAN_ENTRY void __asan_report_load##N(std::uintptr_t a) noexcept {                      \
    ::structo::rt::kasan_runtime<Traits>::report_access(a, N, false, STRUCTO_DETAIL_KASAN_RA(), true);                 \
    __builtin_trap();                                                                                                  \
  }                                                                                                                    \
  [[noreturn]] STRUCTO_DETAIL_KASAN_ENTRY void __asan_report_store##N(std::uintptr_t a) noexcept {                     \
    ::structo::rt::kasan_runtime<Traits>::report_access(a, N, true, STRUCTO_DETAIL_KASAN_RA(), true);                  \
    __builtin_trap();                                                                                                  \
  }

#define STRUCTO_DETAIL_KASAN_U(p) reinterpret_cast<std::uintptr_t>(p)

// Use-after-return is not supported: returning 0 keeps the frame on the real stack.
#define STRUCTO_DETAIL_KASAN_STACK_MALLOC(N)                                                                           \
  STRUCTO_DETAIL_KASAN_ENTRY std::uintptr_t __asan_stack_malloc_##N(std::uintptr_t) noexcept { return 0; }             \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_stack_free_##N(std::uintptr_t, std::uintptr_t) noexcept {}

#define STRUCTO_DETAIL_KASAN_SET_SHADOW(Traits, XX)                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_set_shadow_##XX(std::uintptr_t shadow, std::size_t size) noexcept {           \
    ::structo::rt::kasan_runtime<Traits>::set_shadow_range(shadow, size, 0x##XX);                                      \
  }

#if defined(__clang__) || defined(__GNUC__)
/**
 * @brief Defines every `__asan_*` function the compiler calls under `-fsanitize=kernel-address`, routed to
 * `structo::rt::kasan_runtime<Traits>`. Expand once, at namespace scope, in a translation unit compiled without
 * `-fsanitize=kernel-address`.
 */
#define STRUCTO_KASAN_RUNTIME(Traits)                                                                                  \
  extern "C" {                                                                                                         \
  STRUCTO_DETAIL_KASAN_SIZED(Traits, 1)                                                                                \
  STRUCTO_DETAIL_KASAN_SIZED(Traits, 2)                                                                                \
  STRUCTO_DETAIL_KASAN_SIZED(Traits, 4)                                                                                \
  STRUCTO_DETAIL_KASAN_SIZED(Traits, 8)                                                                                \
  STRUCTO_DETAIL_KASAN_SIZED(Traits, 16)                                                                               \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_loadN_noabort(std::uintptr_t a, std::size_t n) noexcept {                     \
    ::structo::rt::kasan_runtime<Traits>::check(a, n, false, STRUCTO_DETAIL_KASAN_RA());                               \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_storeN_noabort(std::uintptr_t a, std::size_t n) noexcept {                    \
    ::structo::rt::kasan_runtime<Traits>::check(a, n, true, STRUCTO_DETAIL_KASAN_RA());                                \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_loadN(std::uintptr_t a, std::size_t n) noexcept {                             \
    ::structo::rt::kasan_runtime<Traits>::check(a, n, false, STRUCTO_DETAIL_KASAN_RA(), true);                         \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_storeN(std::uintptr_t a, std::size_t n) noexcept {                            \
    ::structo::rt::kasan_runtime<Traits>::check(a, n, true, STRUCTO_DETAIL_KASAN_RA(), true);                          \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_report_load_n_noabort(std::uintptr_t a, std::size_t n) noexcept {             \
    ::structo::rt::kasan_runtime<Traits>::report_access(a, n, false, STRUCTO_DETAIL_KASAN_RA(), false);                \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_report_store_n_noabort(std::uintptr_t a, std::size_t n) noexcept {            \
    ::structo::rt::kasan_runtime<Traits>::report_access(a, n, true, STRUCTO_DETAIL_KASAN_RA(), false);                 \
  }                                                                                                                    \
  [[noreturn]] STRUCTO_DETAIL_KASAN_ENTRY void __asan_report_load_n(std::uintptr_t a, std::size_t n) noexcept {        \
    ::structo::rt::kasan_runtime<Traits>::report_access(a, n, false, STRUCTO_DETAIL_KASAN_RA(), true);                 \
    __builtin_trap();                                                                                                  \
  }                                                                                                                    \
  [[noreturn]] STRUCTO_DETAIL_KASAN_ENTRY void __asan_report_store_n(std::uintptr_t a, std::size_t n) noexcept {       \
    ::structo::rt::kasan_runtime<Traits>::report_access(a, n, true, STRUCTO_DETAIL_KASAN_RA(), true);                  \
    __builtin_trap();                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_register_globals(const ::structo::rt::detail::asan_global *g,                 \
                                                          std::size_t n) noexcept {                                    \
    RELOCO_UNSAFE("the compiler passes a translation unit's descriptor table, alive until it is unregistered") {       \
      ::structo::rt::kasan_runtime<Traits>::register_globals(g, n);                                                    \
    }                                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_unregister_globals(const ::structo::rt::detail::asan_global *g,               \
                                                            std::size_t n) noexcept {                                  \
    ::structo::rt::kasan_runtime<Traits>::unregister_globals(g, n);                                                    \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_alloca_poison(std::uintptr_t a, std::size_t n) noexcept {                     \
    ::structo::rt::kasan_runtime<Traits>::alloca_poison(a, n);                                                         \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_allocas_unpoison(std::uintptr_t top, std::uintptr_t bottom) noexcept {        \
    ::structo::rt::kasan_runtime<Traits>::allocas_unpoison(top, bottom);                                               \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_poison_stack_memory(std::uintptr_t a, std::size_t n) noexcept {               \
    ::structo::rt::kasan_runtime<Traits>::poison(a, n, ::structo::rt::kasan_shadow::use_after_scope);                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_unpoison_stack_memory(std::uintptr_t a, std::size_t n) noexcept {             \
    ::structo::rt::kasan_runtime<Traits>::unpoison(a, n);                                                              \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_SET_SHADOW(Traits, 00)                                                                          \
  STRUCTO_DETAIL_KASAN_SET_SHADOW(Traits, f1)                                                                          \
  STRUCTO_DETAIL_KASAN_SET_SHADOW(Traits, f2)                                                                          \
  STRUCTO_DETAIL_KASAN_SET_SHADOW(Traits, f3)                                                                          \
  STRUCTO_DETAIL_KASAN_SET_SHADOW(Traits, f5)                                                                          \
  STRUCTO_DETAIL_KASAN_SET_SHADOW(Traits, f8)                                                                          \
  STRUCTO_DETAIL_KASAN_STACK_MALLOC(0)                                                                                 \
  STRUCTO_DETAIL_KASAN_STACK_MALLOC(1)                                                                                 \
  STRUCTO_DETAIL_KASAN_STACK_MALLOC(2)                                                                                 \
  STRUCTO_DETAIL_KASAN_STACK_MALLOC(3)                                                                                 \
  STRUCTO_DETAIL_KASAN_STACK_MALLOC(4)                                                                                 \
  STRUCTO_DETAIL_KASAN_STACK_MALLOC(5)                                                                                 \
  STRUCTO_DETAIL_KASAN_STACK_MALLOC(6)                                                                                 \
  STRUCTO_DETAIL_KASAN_STACK_MALLOC(7)                                                                                 \
  STRUCTO_DETAIL_KASAN_STACK_MALLOC(8)                                                                                 \
  STRUCTO_DETAIL_KASAN_STACK_MALLOC(9)                                                                                 \
  STRUCTO_DETAIL_KASAN_STACK_MALLOC(10)                                                                                \
  /* Use-after-return is off: frames stay on the real stack (GCC tests this flag before calling stack_malloc). */      \
  RELOCO_UNSAFE_ATTR("a compiler ABI symbol, defined once in the image")                                               \
  int __asan_option_detect_stack_use_after_return = 0;                                                                 \
  /* The public sanitizer interface below is declared without noexcept in <sanitizer/asan_interface.h>,          */    \
  /* <sanitizer/common_interface_defs.h> and libstdc++, so these definitions must match.                            */ \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_poison_memory_region(void const volatile *a,                                  \
                                                              std::size_t n) /* public ABI */ {                        \
    ::structo::rt::kasan_runtime<Traits>::poison_region(reinterpret_cast<std::uintptr_t>(a), n);                       \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_unpoison_memory_region(void const volatile *a,                                \
                                                                std::size_t n) /* public ABI */ {                      \
    ::structo::rt::kasan_runtime<Traits>::unpoison_region(reinterpret_cast<std::uintptr_t>(a), n);                     \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY int __asan_address_is_poisoned(void const volatile *a) /* public ABI */ {                 \
    return ::structo::rt::kasan_runtime<Traits>::address_is_poisoned(reinterpret_cast<std::uintptr_t>(a)) ? 1 : 0;     \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void *__asan_region_is_poisoned(void *a, std::size_t n) /* public ABI */ {                \
    return reinterpret_cast<void *>(                                                                                   \
        ::structo::rt::kasan_runtime<Traits>::region_is_poisoned(reinterpret_cast<std::uintptr_t>(a), n));             \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __sanitizer_annotate_contiguous_container(const void *beg, const void *end,          \
                                                                            const void *old_mid,                       \
                                                                            const void *new_mid) /* public ABI */ {    \
    ::structo::rt::kasan_runtime<Traits>::annotate_container(                                                          \
        STRUCTO_DETAIL_KASAN_U(beg), STRUCTO_DETAIL_KASAN_U(end), STRUCTO_DETAIL_KASAN_U(beg),                         \
        STRUCTO_DETAIL_KASAN_U(old_mid), STRUCTO_DETAIL_KASAN_U(beg), STRUCTO_DETAIL_KASAN_U(new_mid));                \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void                                                                                      \
  __sanitizer_annotate_double_ended_contiguous_container(const void *storage_beg, const void *storage_end,             \
                                                         const void *old_beg, const void *old_end,                     \
                                                         const void *new_beg, const void *new_end) /* public ABI */ {  \
    ::structo::rt::kasan_runtime<Traits>::annotate_container(                                                          \
        STRUCTO_DETAIL_KASAN_U(storage_beg), STRUCTO_DETAIL_KASAN_U(storage_end), STRUCTO_DETAIL_KASAN_U(old_beg),     \
        STRUCTO_DETAIL_KASAN_U(old_end), STRUCTO_DETAIL_KASAN_U(new_beg), STRUCTO_DETAIL_KASAN_U(new_end));            \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY const void *                                                                              \
  __sanitizer_contiguous_container_find_bad_address(const void *beg, const void *mid,                                  \
                                                    const void *end) /* public ABI */ {                                \
    return reinterpret_cast<const void *>(::structo::rt::kasan_runtime<Traits>::container_mismatch(                    \
        STRUCTO_DETAIL_KASAN_U(beg), STRUCTO_DETAIL_KASAN_U(beg), STRUCTO_DETAIL_KASAN_U(mid),                         \
        STRUCTO_DETAIL_KASAN_U(end)));                                                                                 \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY const void *__sanitizer_double_ended_contiguous_container_find_bad_address(               \
      const void *storage_beg, const void *beg, const void *end, const void *storage_end) /* public ABI */ {           \
    return reinterpret_cast<const void *>(::structo::rt::kasan_runtime<Traits>::container_mismatch(                    \
        STRUCTO_DETAIL_KASAN_U(storage_beg), STRUCTO_DETAIL_KASAN_U(beg), STRUCTO_DETAIL_KASAN_U(end),                 \
        STRUCTO_DETAIL_KASAN_U(storage_end)));                                                                         \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY int __sanitizer_verify_contiguous_container(const void *beg, const void *mid,             \
                                                                         const void *end) /* public ABI */ {           \
    return ::structo::rt::kasan_runtime<Traits>::container_mismatch(                                                   \
               STRUCTO_DETAIL_KASAN_U(beg), STRUCTO_DETAIL_KASAN_U(beg), STRUCTO_DETAIL_KASAN_U(mid),                  \
               STRUCTO_DETAIL_KASAN_U(end)) == 0                                                                       \
               ? 1                                                                                                     \
               : 0;                                                                                                    \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY int                                                                                       \
  __sanitizer_verify_double_ended_contiguous_container(const void *storage_beg, const void *beg, const void *end,      \
                                                       const void *storage_end) /* public ABI */ {                     \
    return ::structo::rt::kasan_runtime<Traits>::container_mismatch(                                                   \
               STRUCTO_DETAIL_KASAN_U(storage_beg), STRUCTO_DETAIL_KASAN_U(beg), STRUCTO_DETAIL_KASAN_U(end),          \
               STRUCTO_DETAIL_KASAN_U(storage_end)) == 0                                                               \
               ? 1                                                                                                     \
               : 0;                                                                                                    \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __sanitizer_ptr_cmp(void *a, void *b) noexcept {                                     \
    ::structo::rt::kasan_runtime<Traits>::check_pointer_pair(STRUCTO_DETAIL_KASAN_U(a), STRUCTO_DETAIL_KASAN_U(b),     \
                                                             STRUCTO_DETAIL_KASAN_RA());                               \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void __sanitizer_ptr_sub(void *a, void *b) noexcept {                                     \
    ::structo::rt::kasan_runtime<Traits>::check_pointer_pair(STRUCTO_DETAIL_KASAN_U(a), STRUCTO_DETAIL_KASAN_U(b),     \
                                                             STRUCTO_DETAIL_KASAN_RA());                               \
  }                                                                                                                    \
  /* Init-order checking and stack unpoisoning on no-return calls do not apply to kernels. */                          \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_before_dynamic_init(const char *) noexcept {}                                 \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_after_dynamic_init() noexcept {}                                              \
  STRUCTO_DETAIL_KASAN_ENTRY void __asan_handle_no_return() /* public ABI */ {}                                        \
  }

/**
 * @brief Defines `__asan_memcpy`, `__asan_memset` and `__asan_memmove` (Clang's
 * `-mllvm -asan-kernel-mem-intrinsic-prefix=1`): check both ranges, then call the image's `memcpy`/`memset`/
 * `memmove` (through `__builtin_*`), which must not themselves be instrumented.
 */
#define STRUCTO_KASAN_MEM_INTRINSICS(Traits)                                                                           \
  extern "C" {                                                                                                         \
  STRUCTO_DETAIL_KASAN_ENTRY void *__asan_memcpy(void *d, const void *s, std::size_t n) noexcept {                     \
    const auto ra = STRUCTO_DETAIL_KASAN_RA();                                                                         \
    if (::structo::rt::kasan_runtime<Traits>::check(reinterpret_cast<std::uintptr_t>(s), n, false, ra) &&              \
        ::structo::rt::kasan_runtime<Traits>::check(reinterpret_cast<std::uintptr_t>(d), n, true, ra)) {               \
      RELOCO_UNSAFE("both ranges were just checked") { return __builtin_memcpy(d, s, n); }                             \
    }                                                                                                                  \
    return d;                                                                                                          \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void *__asan_memmove(void *d, const void *s, std::size_t n) noexcept {                    \
    const auto ra = STRUCTO_DETAIL_KASAN_RA();                                                                         \
    if (::structo::rt::kasan_runtime<Traits>::check(reinterpret_cast<std::uintptr_t>(s), n, false, ra) &&              \
        ::structo::rt::kasan_runtime<Traits>::check(reinterpret_cast<std::uintptr_t>(d), n, true, ra)) {               \
      RELOCO_UNSAFE("both ranges were just checked") { return __builtin_memmove(d, s, n); }                            \
    }                                                                                                                  \
    return d;                                                                                                          \
  }                                                                                                                    \
  STRUCTO_DETAIL_KASAN_ENTRY void *__asan_memset(void *d, int c, std::size_t n) noexcept {                             \
    if (::structo::rt::kasan_runtime<Traits>::check(reinterpret_cast<std::uintptr_t>(d), n, true,                      \
                                                    STRUCTO_DETAIL_KASAN_RA())) {                                      \
      RELOCO_UNSAFE("both ranges were just checked") { return __builtin_memset(d, c, n); }                             \
    }                                                                                                                  \
    return d;                                                                                                          \
  }                                                                                                                    \
  }
#else
#define STRUCTO_KASAN_RUNTIME(Traits)
#define STRUCTO_KASAN_MEM_INTRINSICS(Traits)
#endif
