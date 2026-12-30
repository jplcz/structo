// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file runtime/ubsan.hpp
 * @brief A small UndefinedBehaviorSanitizer runtime for kernels, hypervisors and firmware built with
 * `-fsanitize=undefined`, which otherwise fail to link for want of the `__ubsan_handle_*` functions.
 *
 * Hosted programs get these handlers from the compiler's runtime (compiler-rt's or GCC's `libubsan`), which needs
 * a C library, threads and `stderr`. This header decodes the same compiler-generated check records and hands each
 * report to a `Traits` policy, which logs it however the environment can; `formatter<ubsan_report>` writes the
 * familiar `file:line:col: runtime error: signed integer overflow: 2147483647 + 1 cannot be represented in type
 * 'int'` line to any `microfmt::sink`.
 *
 * ## Setup
 *
 * Put the handler definitions in exactly one `.cpp` file, and compile that file **without** `-fsanitize=undefined`
 * (as compiler-rt and Linux's `lib/ubsan.c` are), so a fault while reporting cannot recurse:
 * @code
 * #include <structo/runtime/ubsan.hpp>
 *
 * // Off until the console works; turned off again on panic, so a panicking kernel is not drowned in reports.
 * structo::rt::ubsan_switch ubsan_reports; // constant-initialized: usable before constructors run
 *
 * struct kernel_ubsan_traits {
 *   // Optional: while false, recoverable checks are ignored (and reported later if they fire again once true);
 *   // fatal ones skip report() but still halt(). Also the place for a per-CPU "already reporting" guard if
 *   // report() itself may run instrumented code.
 *   static bool enabled() noexcept { return ubsan_reports.enabled(); }
 *   // Required: one report per faulting source location (repeats are suppressed).
 *   static void report(const structo::rt::ubsan_report &r) noexcept {
 *     microfmt::format_to(console_sink(), "{} (pc {:#x})\n", r, r.return_address);
 *   }
 *   // Optional: called after report() for checks that must not continue (`-fno-sanitize-recover`,
 *   // `__builtin_unreachable`, falling off a value-returning function). The default traps.
 *   [[noreturn]] static void halt(const structo::rt::ubsan_report &) noexcept { kernel_panic("UBSan"); }
 * };
 *
 * STRUCTO_UBSAN_RUNTIME(kernel_ubsan_traits)          // for -fsanitize=undefined
 * STRUCTO_UBSAN_MINIMAL_RUNTIME(kernel_ubsan_traits)  // for -fsanitize-minimal-runtime
 * STRUCTO_UBSAN_VPTR_RUNTIME(kernel_ubsan_traits)     // for -fsanitize=vptr (C++ with RTTI)
 *
 * void console_init() { ...; ubsan_reports.enable(); }
 * [[noreturn]] void kernel_panic(const char *why) { ubsan_reports.disable(); ... }
 * @endcode
 *
 * Compiler flags for the rest of the image: Clang `-fsanitize=undefined -fno-sanitize-link-runtime`; GCC
 * `-fsanitize=undefined` (`-nostdlib` builds do not link `libubsan`). Both include the vptr check when RTTI is on
 * (Clang) or with an explicit `-fsanitize=vptr` (GCC): then also expand `STRUCTO_UBSAN_VPTR_RUNTIME`, or pass
 * `-fno-sanitize=vptr`. With `-fno-sanitize-recover=...` the compiler
 * calls the `_abort` handlers, which report and then halt. `-fsanitize-minimal-runtime` (Clang) calls argument-less
 * `_minimal` handlers instead, so reports only carry the check and the faulting address; `-fsanitize-trap` needs no
 * runtime at all.
 *
 * ## What is reported
 *
 * Integer overflow, division, shifts, array bounds, null/misaligned/undersized pointer use, alignment assumptions,
 * pointer arithmetic overflow, unreachable code, missing returns, VLA bounds, float-to-int casts, invalid `bool` and
 * enum loads, implicit conversions, `ctz`/`clz` of zero, `nonnull`/`_Nonnull` violations and calls through a wrongly
 * typed function pointer; with `STRUCTO_UBSAN_VPTR_RUNTIME`, member calls, member accesses, downcasts and
 * `typeid`/`dynamic_cast` on objects whose dynamic type is wrong (`-fsanitize=vptr`, decided by walking the Itanium
 * C++ ABI RTTI; the handler file itself needs neither RTTI nor libsupc++). Not covered: CFI (`-fsanitize=cfi`, a
 * separate sanitizer), Objective-C, and the vptr check on the Microsoft ABI or arm64e (pointer-authenticated
 * vtables). Integer values are printed in decimal
 * (128-bit values that do not fit 64 bits in hex); floating-point values are printed as their raw bits, so no
 * floating-point formatting code is needed.
 *
 * Like compiler-rt, a recoverable check reports once per source location: the handler claims the location by
 * atomically overwriting the column in the compiler-emitted (writable) record.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <microfmt/inspector/demangle.hpp>
#include <microfmt/microfmt.hpp>
#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <type_traits>
#include <utility>

#if defined(__clang__) || defined(__GNUC__)
#define STRUCTO_RT_NO_SANITIZE __attribute__((no_sanitize("undefined")))
#else
#define STRUCTO_RT_NO_SANITIZE
#endif

namespace structo::rt {

/** @brief Which check fired. */
enum class ubsan_check : std::uint8_t {
  add_overflow,
  sub_overflow,
  mul_overflow,
  negate_overflow,
  divrem_overflow,
  shift_out_of_bounds,
  out_of_bounds,
  local_out_of_bounds, ///< `-fsanitize=local-bounds`: no source location, only the address.
  type_mismatch,
  alignment_assumption,
  return_alignment_assumption, ///< `assume_aligned` on a function's return value.
  pointer_overflow,
  builtin_unreachable,
  missing_return,
  vla_bound_not_positive,
  float_cast_overflow,
  load_invalid_value,
  implicit_conversion,
  invalid_builtin,
  nonnull_return,
  nullability_return,
  nonnull_arg,
  nullability_arg,
  function_type_mismatch,
  dynamic_type_mismatch, ///< `-fsanitize=vptr`: the object's dynamic type is wrong (`STRUCTO_UBSAN_VPTR_RUNTIME`).
  invalid_objc_cast,     ///< Minimal runtime only.
  cfi_check_fail,        ///< Minimal runtime only.
};

/** @brief The check's name as compiler-rt spells it in minimal-runtime reports: `add-overflow`, ... */
[[nodiscard]] constexpr microfmt::string_view ubsan_check_name(ubsan_check c) noexcept {
  switch (c) {
  case ubsan_check::add_overflow:
    return "add-overflow";
  case ubsan_check::sub_overflow:
    return "sub-overflow";
  case ubsan_check::mul_overflow:
    return "mul-overflow";
  case ubsan_check::negate_overflow:
    return "negate-overflow";
  case ubsan_check::divrem_overflow:
    return "divrem-overflow";
  case ubsan_check::shift_out_of_bounds:
    return "shift-out-of-bounds";
  case ubsan_check::out_of_bounds:
    return "out-of-bounds";
  case ubsan_check::local_out_of_bounds:
    return "local-out-of-bounds";
  case ubsan_check::type_mismatch:
    return "type-mismatch";
  case ubsan_check::alignment_assumption:
  case ubsan_check::return_alignment_assumption:
    return "alignment-assumption";
  case ubsan_check::pointer_overflow:
    return "pointer-overflow";
  case ubsan_check::builtin_unreachable:
    return "builtin-unreachable";
  case ubsan_check::missing_return:
    return "missing-return";
  case ubsan_check::vla_bound_not_positive:
    return "vla-bound-not-positive";
  case ubsan_check::float_cast_overflow:
    return "float-cast-overflow";
  case ubsan_check::load_invalid_value:
    return "load-invalid-value";
  case ubsan_check::implicit_conversion:
    return "implicit-conversion";
  case ubsan_check::invalid_builtin:
    return "invalid-builtin";
  case ubsan_check::nonnull_return:
    return "nonnull-return";
  case ubsan_check::nullability_return:
    return "nullability-return";
  case ubsan_check::nonnull_arg:
    return "nonnull-arg";
  case ubsan_check::nullability_arg:
    return "nullability-arg";
  case ubsan_check::function_type_mismatch:
    return "function-type-mismatch";
  case ubsan_check::dynamic_type_mismatch:
    return "dynamic-type-mismatch";
  case ubsan_check::invalid_objc_cast:
    return "invalid-objc-cast";
  case ubsan_check::cfi_check_fail:
    return "cfi-check-fail";
  }
  return "unknown";
}

/** @brief Where a check fired; `file` is empty when unknown (minimal runtime). */
struct ubsan_location {
  microfmt::string_view file;
  std::uint32_t line{0};
  std::uint32_t column{0};
};

namespace detail {

// The compiler-generated check records (compiler-rt `ubsan_handlers.h` / GCC `ubsan.c` ABI). They are emitted by
// the compiler, so their layout, raw pointers and trailing name array are fixed by it, not by this library.
struct ubsan_raw_location {
  const char *file;
  std::uint32_t line;
  std::uint32_t column;
};

struct ubsan_type_descriptor {
  std::uint16_t kind; ///< 0 integer, 1 floating point, others not decoded here.
  std::uint16_t info; ///< Integer: `log2(bits) << 1 | is_signed`; floating point: bits.
  RELOCO_UNSAFE("compiler ABI: the NUL-terminated name runs on past the array, as long as needed")
  char name[1]; ///< NUL-terminated, quotes included (`'int'`); really as long as needed.
};

struct ubsan_overflow_data {
  ubsan_raw_location loc;
  const ubsan_type_descriptor *type;
};

struct ubsan_shift_data {
  ubsan_raw_location loc;
  const ubsan_type_descriptor *lhs_type;
  const ubsan_type_descriptor *rhs_type;
};

struct ubsan_out_of_bounds_data {
  ubsan_raw_location loc;
  const ubsan_type_descriptor *array_type;
  const ubsan_type_descriptor *index_type;
};

struct ubsan_type_mismatch_data {
  ubsan_raw_location loc;
  const ubsan_type_descriptor *type;
  unsigned char log_alignment;
  unsigned char type_check_kind;
};

struct ubsan_alignment_assumption_data {
  ubsan_raw_location loc;
  ubsan_raw_location assumption_loc;
  const ubsan_type_descriptor *type;
};

/** @brief `return_alignment_assumption`: where `assume_aligned` was written; the `return` comes separately. */
struct ubsan_return_alignment_assumption_data {
  ubsan_raw_location attr_loc;
  const ubsan_type_descriptor *type;
};

/** @brief `pointer_overflow`, `builtin_unreachable`, `missing_return`. */
struct ubsan_location_data {
  ubsan_raw_location loc;
};

/** @brief `vla_bound_not_positive`, `load_invalid_value`, `function_type_mismatch`. */
struct ubsan_typed_data {
  ubsan_raw_location loc;
  const ubsan_type_descriptor *type;
};

struct ubsan_float_cast_data {
  ubsan_raw_location loc;
  const ubsan_type_descriptor *from_type;
  const ubsan_type_descriptor *to_type;
};

struct ubsan_implicit_conversion_data {
  ubsan_raw_location loc;
  const ubsan_type_descriptor *from_type;
  const ubsan_type_descriptor *to_type;
  unsigned char kind;
  std::uint32_t bitfield_bits;
};

struct ubsan_invalid_builtin_data {
  ubsan_raw_location loc;
  unsigned char kind;
};

struct ubsan_nonnull_return_data {
  ubsan_raw_location attr_loc;
};

struct ubsan_nonnull_arg_data {
  ubsan_raw_location loc;
  ubsan_raw_location attr_loc;
  int arg_index;
};

/** @brief `-fsanitize=vptr`: `type_info` is the Itanium `__class_type_info` of the static type. */
struct ubsan_dynamic_type_cache_miss_data {
  ubsan_raw_location loc;
  const ubsan_type_descriptor *type;
  const void *type_info;
  unsigned char type_check_kind;
};

/**
 * @brief What `formatter<ubsan_report>` needs beyond the public fields: the compiler's record for the failing check
 * and the handler's value handles (wide values are pointers to them). Only the runtime fills one; an empty payload
 * formats as the check's name.
 */
class ubsan_payload {
public:
  ubsan_payload() noexcept = default;
  RELOCO_UNSAFE("callers pass the compiler's record for check (or null, for pointer_overflow and local_out_of_bounds) "
                "and its handler's value handles; the record and what the handles point to stay valid while the "
                "payload is used")
  ubsan_payload(ubsan_check check, const void *data, reloco::array<std::uintptr_t, 3> values) noexcept
      : check_(check), data_(data), values_(values) {}

  /** @brief The check the record belongs to (the report's own `check` may be changed after the fact). */
  [[nodiscard]] ubsan_check check() const noexcept { return check_; }
  [[nodiscard]] const void *data() const noexcept { return data_; }
  [[nodiscard]] const reloco::array<std::uintptr_t, 3> &values() const noexcept RELOCO_LIFETIMEBOUND { return values_; }
  /** @brief Nothing to decode: no record for a check that needs one (a default-constructed payload). */
  [[nodiscard]] bool empty() const noexcept {
    return data_ == nullptr && check_ != ubsan_check::pointer_overflow && check_ != ubsan_check::local_out_of_bounds;
  }

private:
  ubsan_check check_{};
  const void *data_ = nullptr;
  reloco::array<std::uintptr_t, 3> values_{};
};

RELOCO_UNSAFE("callers pass null or a type descriptor the compiler emitted: its name is NUL-terminated and static")
STRUCTO_RT_NO_SANITIZE inline microfmt::string_view
ubsan_type_name(const ubsan_type_descriptor *type RELOCO_LIFETIMEBOUND) noexcept {
  RELOCO_UNSAFE("callers pass null or a type descriptor the compiler emitted: its name is NUL-terminated and static") {
    return type != nullptr ? microfmt::string_view(type->name) : microfmt::string_view("<unknown type>");
  }
}

STRUCTO_RT_NO_SANITIZE inline ubsan_location ubsan_public_location(const ubsan_raw_location &loc,
                                                                   std::uint32_t column) noexcept {
  RELOCO_UNSAFE("the compiler's names are NUL-terminated constants") {
    return ubsan_location{loc.file != nullptr ? microfmt::string_view(loc.file) : microfmt::string_view(), loc.line,
                          column};
  }
}

} // namespace detail

/**
 * @brief One finding, as handed to `Traits::report`/`Traits::halt`. Format it with `{}` for the full message;
 * `check`, `location` and `return_address` are there for filtering or custom output.
 */
struct ubsan_report {
  ubsan_check check{};
  bool fatal{false};                ///< `halt` follows: an `_abort` handler, unreachable code or a missing return.
  bool minimal{false};              ///< From `-fsanitize-minimal-runtime`: no location or values.
  ubsan_location location{};        ///< For `nonnull_return`, the `return` statement.
  std::uintptr_t return_address{0}; ///< The instrumented code's address (the handler's return address).
  detail::ubsan_payload payload{};  ///< For the formatter.
};

namespace detail {

template <typename T, typename = void> struct ubsan_has_enabled : std::false_type {};
template <typename T>
struct ubsan_has_enabled<T, std::void_t<decltype(static_cast<bool>(T::enabled()))>> : std::true_type {};

template <typename T, typename = void> struct ubsan_has_halt : std::false_type {};
template <typename T>
struct ubsan_has_halt<T, std::void_t<decltype(T::halt(std::declval<const ubsan_report &>()))>> : std::true_type {};

// ----------------------------------------------------------------------------
// -fsanitize=vptr: Itanium C++ ABI RTTI walk (ABI section 2.9.5), without RTTI or dynamic_cast in this file
// ----------------------------------------------------------------------------

/** @brief Number of slots in the compiler's inline vptr check cache (compiler-rt's `VptrTypeCacheSize`). */
inline constexpr std::size_t ubsan_vptr_cache_size = 128;
/** @brief Offsets to the top of an object beyond this mean a garbage vptr (compiler-rt's `VptrMaxOffsetToTop`). */
inline constexpr std::intptr_t ubsan_vptr_max_offset_to_top = std::intptr_t{1} << 20;
/** @brief Deepest class hierarchy walked; deeper (or cyclic, i.e. corrupt) chains count as "not derived". */
inline constexpr int ubsan_vptr_max_depth = 64;

// The ABI's RTTI objects, as plain structs: each starts with std::type_info's vptr and mangled name.
struct itanium_class_type_info {
  const void *vptr;
  const char *name;
};
struct itanium_si_class_type_info {
  itanium_class_type_info header;
  const itanium_class_type_info *base_type;
};
struct itanium_base_class_type_info {
  const itanium_class_type_info *base_type;
  long offset_flags; ///< Offset `<< 8`, `| 1` virtual, `| 2` public.
};
struct itanium_vmi_class_type_info {
  itanium_class_type_info header;
  unsigned int flags;
  unsigned int base_count;
  RELOCO_UNSAFE("Itanium ABI: really base_count entries, which readers bound by base_count")
  itanium_base_class_type_info base_info[1]; ///< Really `base_count` entries.
};
/** @brief The two words before the address a vptr points at. */
struct itanium_vtable_prefix {
  std::intptr_t offset_to_top;
  const itanium_class_type_info *type_info;
};

#if defined(__clang__) || defined(__GNUC__)
#define STRUCTO_DETAIL_UBSAN_STR2(x) #x
#define STRUCTO_DETAIL_UBSAN_STR(x) STRUCTO_DETAIL_UBSAN_STR2(x)
#ifdef __USER_LABEL_PREFIX__
#define STRUCTO_DETAIL_UBSAN_ASM_NAME(n) STRUCTO_DETAIL_UBSAN_STR(__USER_LABEL_PREFIX__) n
#else
#define STRUCTO_DETAIL_UBSAN_ASM_NAME(n) n
#endif
// The vtables of the three class type_info kinds, from libsupc++/libc++abi. Weak, so referencing them adds no
// link dependency: a program using RTTI already links them, and without them no object can have a class type.
extern const char
    itanium_class_type_info_vtable __asm__(STRUCTO_DETAIL_UBSAN_ASM_NAME("_ZTVN10__cxxabiv117__class_type_infoE"))
        __attribute__((weak));
extern const char
    itanium_si_class_type_info_vtable __asm__(STRUCTO_DETAIL_UBSAN_ASM_NAME("_ZTVN10__cxxabiv120__si_class_type_infoE"))
        __attribute__((weak));
extern const char itanium_vmi_class_type_info_vtable __asm__(
    STRUCTO_DETAIL_UBSAN_ASM_NAME("_ZTVN10__cxxabiv121__vmi_class_type_infoE")) __attribute__((weak));
#undef STRUCTO_DETAIL_UBSAN_ASM_NAME
#undef STRUCTO_DETAIL_UBSAN_STR
#undef STRUCTO_DETAIL_UBSAN_STR2
#endif

template <typename T, typename = void> struct ubsan_has_readable : std::false_type {};
template <typename T>
struct ubsan_has_readable<T, std::void_t<decltype(static_cast<bool>(T::readable(std::uintptr_t{}, std::size_t{})))>>
    : std::true_type {};

/** @brief `Traits::readable(address, size)` if provided (to reject vptrs into unmapped memory), else true. */
template <typename Traits> STRUCTO_RT_NO_SANITIZE bool ubsan_readable(const void *p, std::size_t size) noexcept {
  if (p == nullptr) {
    return false;
  }
  if constexpr (ubsan_has_readable<Traits>::value) {
    return static_cast<bool>(Traits::readable(reinterpret_cast<std::uintptr_t>(p), size));
  } else {
    return true;
  }
}

enum class itanium_class_kind : std::uint8_t { not_a_class, no_bases, single_base, multiple_bases };

RELOCO_UNSAFE("callers pass a readable type_info")
STRUCTO_RT_NO_SANITIZE inline itanium_class_kind ubsan_class_kind(const itanium_class_type_info *ti) noexcept {
  RELOCO_UNSAFE("callers pass a readable type_info") {
#if defined(__clang__) || defined(__GNUC__)
    // A type_info object's vptr points two words into its class's vtable (past offset-to-top and the type_info).
    const auto points_into = [ti](const char &vtable) noexcept {
      const auto base = reinterpret_cast<std::uintptr_t>(&vtable);
      return base != 0 && reinterpret_cast<std::uintptr_t>(ti->vptr) == base + 2 * sizeof(void *);
    };
    if (points_into(itanium_si_class_type_info_vtable)) {
      return itanium_class_kind::single_base;
    }
    if (points_into(itanium_vmi_class_type_info_vtable)) {
      return itanium_class_kind::multiple_bases;
    }
    if (points_into(itanium_class_type_info_vtable)) {
      return itanium_class_kind::no_bases;
    }
#else
    static_cast<void>(ti);
#endif
    return itanium_class_kind::not_a_class;
  }
}

/**
 * @brief Whether two type_infos name the same type: same object, or (as libsupc++ does without merged names) same
 * mangled name, unless either is marked `*` (local types, which must compare by address).
 */
RELOCO_UNSAFE("callers pass readable type_infos whose names are null or NUL-terminated")
STRUCTO_RT_NO_SANITIZE inline bool ubsan_same_type(const itanium_class_type_info *a,
                                                   const itanium_class_type_info *b) noexcept {
  RELOCO_UNSAFE("callers pass readable type_infos whose names are null or NUL-terminated") {
    if (a == b || a->name == b->name) {
      return true;
    }
    const char *x = a->name;
    const char *y = b->name;
    if (x == nullptr || y == nullptr || *x == '*' || *y == '*') {
      return false;
    }
    while (*x != '\0' && *x == *y) {
      ++x;
      ++y;
    }
    return *x == *y;
  }
}

/** @brief compiler-rt's `isDerivedFromAtOffset`: is there a @p base subobject at @p offset within @p derived? */
template <typename Traits>
RELOCO_UNSAFE("callers pass type_infos the compiler emitted or the RTTI walk reached; without Traits::readable each "
              "must be readable")
STRUCTO_RT_NO_SANITIZE
    bool ubsan_derived_at_offset(const itanium_class_type_info *derived, const itanium_class_type_info *base,
                                 std::intptr_t offset, int depth = 0) noexcept {
  RELOCO_UNSAFE("callers pass type_infos the compiler emitted or the RTTI walk reached; without Traits::readable each "
                "must be readable") {
    if (depth > ubsan_vptr_max_depth || !ubsan_readable<Traits>(derived, sizeof(itanium_vmi_class_type_info))) {
      return false;
    }
    if (ubsan_same_type(derived, base)) {
      return offset == 0;
    }
    switch (ubsan_class_kind(derived)) {
    case itanium_class_kind::single_base:
      return ubsan_derived_at_offset<Traits>(reinterpret_cast<const itanium_si_class_type_info *>(derived)->base_type,
                                             base, offset, depth + 1);
    case itanium_class_kind::multiple_bases: {
      const auto *vmi = reinterpret_cast<const itanium_vmi_class_type_info *>(derived);
      if (!ubsan_readable<Traits>(vmi, sizeof(*vmi) + vmi->base_count * sizeof(itanium_base_class_type_info))) {
        return false;
      }
      for (unsigned int i = 0; i != vmi->base_count; ++i) {
        const itanium_base_class_type_info &b = vmi->base_info[i];
        if ((b.offset_flags & 1) != 0) {
          return true; // a virtual base's offset is only known from the vtable: give the benefit of the doubt
        }
        if (ubsan_derived_at_offset<Traits>(b.base_type, base, offset - (b.offset_flags >> 8), depth + 1)) {
          return true;
        }
      }
      return false;
    }
    case itanium_class_kind::no_bases:
    case itanium_class_kind::not_a_class:
      break;
    }
    return false;
  }
}

/** @brief The vtable prefix for @p object, or null when its vptr does not lead to one. */
template <typename Traits>
RELOCO_UNSAFE("callers pass the address of the object the instrumented code checks; without Traits::readable it must "
              "hold a readable vptr")
STRUCTO_RT_NO_SANITIZE const itanium_vtable_prefix *ubsan_vtable_prefix(std::uintptr_t object) noexcept {
  RELOCO_UNSAFE("callers pass the address of the object the instrumented code checks; without Traits::readable it must "
                "hold a readable vptr") {
    const auto *vptr_slot = reinterpret_cast<const itanium_vtable_prefix *const *>(object);
    if (!ubsan_readable<Traits>(vptr_slot, sizeof(void *))) {
      return nullptr;
    }
    const itanium_vtable_prefix *vptr = *vptr_slot;
    if (vptr == nullptr) {
      return nullptr;
    }
    const itanium_vtable_prefix *prefix = vptr - 1;
    if (!ubsan_readable<Traits>(prefix, sizeof(*prefix)) || prefix->type_info == nullptr) {
      return nullptr;
    }
    return prefix;
  }
}

/** @brief compiler-rt's `checkDynamicType` without its cache: does @p object really contain a @p type? */
template <typename Traits>
RELOCO_UNSAFE("callers pass the address of the object the instrumented code checks; without Traits::readable it must "
              "hold a readable vptr; type is the compiler's static type_info")
STRUCTO_RT_NO_SANITIZE bool ubsan_dynamic_type_matches(std::uintptr_t object, const void *type) noexcept {
  RELOCO_UNSAFE("callers pass the address of the object the instrumented code checks; without Traits::readable it must "
                "hold a readable vptr; type is the compiler's static type_info") {
    const itanium_vtable_prefix *prefix = ubsan_vtable_prefix<Traits>(object);
    if (prefix == nullptr || prefix->offset_to_top < -ubsan_vptr_max_offset_to_top ||
        prefix->offset_to_top > ubsan_vptr_max_offset_to_top) {
      return false;
    }
    const itanium_class_type_info *derived = prefix->type_info;
    if (!ubsan_readable<Traits>(derived, sizeof(*derived)) ||
        ubsan_class_kind(derived) == itanium_class_kind::not_a_class) {
      return false;
    }
    return ubsan_derived_at_offset<Traits>(derived, static_cast<const itanium_class_type_info *>(type),
                                           -prefix->offset_to_top);
  }
}

/** @brief What the object really is: its most-derived type's mangled name (null if the vptr is bad) and offset. */
struct ubsan_dynamic_type {
  const char *most_derived{nullptr};
  std::intptr_t offset{0}; ///< Of the object within the most-derived one; set even when out of range.
};

template <typename Traits>
RELOCO_UNSAFE("callers pass the address of the object the instrumented code checks; without Traits::readable it must "
              "hold a readable vptr")
STRUCTO_RT_NO_SANITIZE ubsan_dynamic_type ubsan_dynamic_type_of(std::uintptr_t object) noexcept {
  RELOCO_UNSAFE("callers pass the address of the object the instrumented code checks; without Traits::readable it must "
                "hold a readable vptr") {
    const itanium_vtable_prefix *prefix = ubsan_vtable_prefix<Traits>(object);
    if (prefix == nullptr) {
      return {};
    }
    if (prefix->offset_to_top < -ubsan_vptr_max_offset_to_top || prefix->offset_to_top > ubsan_vptr_max_offset_to_top) {
      return {nullptr, -prefix->offset_to_top};
    }
    if (!ubsan_readable<Traits>(prefix->type_info, sizeof(itanium_class_type_info))) {
      return {};
    }
    return {prefix->type_info->name, -prefix->offset_to_top};
  }
}

#ifndef STRUCTO_UBSAN_VPTR_SEEN_ENTRIES
/**
 * @brief Slots in the set of (dynamic type, static type) hashes already verified, behind the compiler's 128-entry
 * inline cache. Each is a pointer-sized word; 0 disables the set (every inline cache miss walks the RTTI again).
 */
#define STRUCTO_UBSAN_VPTR_SEEN_ENTRIES 509
#endif

/** @brief The verified-hash set (compiler-rt's `__ubsan_vptr_hash_set`, smaller). One per `Traits`. */
template <typename Traits> struct ubsan_vptr_seen {
  static constexpr std::size_t entries = STRUCTO_UBSAN_VPTR_SEEN_ENTRIES;
  static inline reloco::array<std::atomic<std::uintptr_t>, entries == 0 ? 1 : entries> slots{};

  /** @brief The slot holding @p hash, or the slot to store it in; null when the set is disabled. */
  STRUCTO_RT_NO_SANITIZE static std::atomic<std::uintptr_t> *bucket(std::uintptr_t hash) noexcept {
    if constexpr (entries == 0) {
      return nullptr;
    } else {
      const std::size_t first = static_cast<std::size_t>(hash % entries);
      const std::size_t step = static_cast<std::size_t>((hash >> 16) % (entries > 1 ? entries - 1 : 1)) + 1;
      std::size_t probe = first;
      for (int tries = 0; tries < 5; ++tries) {
        const std::uintptr_t v = slots[probe].load(std::memory_order_relaxed);
        if (v == 0 || v == hash) {
          return &slots[probe];
        }
        probe = (probe + step) % entries;
      }
      return &slots[first];
    }
  }
};

} // namespace detail
} // namespace structo::rt

/** @brief The compiler's inline vptr check cache; defined by `STRUCTO_UBSAN_VPTR_RUNTIME`. Its size is ABI. */
extern "C" RELOCO_UNSAFE_ATTR("a compiler ABI symbol, defined once in the image")
    RELOCO_UNSAFE("compiler ABI: instrumented code indexes it by hash modulo its size") std::uintptr_t
    __ubsan_vptr_type_cache[structo::rt::detail::ubsan_vptr_cache_size]; // NOLINT

namespace structo::rt {
namespace detail {

/**
 * @brief The whole `-fsanitize=vptr` slow path: true when @p object holds a @p type after all (the compiler's
 * inline cache just missed), in which case @p hash is remembered so the inline check passes next time.
 */
template <typename Traits>
RELOCO_UNSAFE("callers pass the address of the object the instrumented code checks; without Traits::readable it must "
              "hold a readable vptr; type is the compiler's static type_info; __ubsan_vptr_type_cache is defined "
              "(STRUCTO_UBSAN_VPTR_RUNTIME)")
STRUCTO_RT_NO_SANITIZE bool ubsan_vptr_check(std::uintptr_t object, const void *type, std::uintptr_t hash) noexcept {
  RELOCO_UNSAFE("callers pass the address of the object the instrumented code checks; without Traits::readable it must "
                "hold a readable vptr; type is the compiler's static type_info; __ubsan_vptr_type_cache is defined "
                "(STRUCTO_UBSAN_VPTR_RUNTIME)") {
    std::atomic<std::uintptr_t> *seen = ubsan_vptr_seen<Traits>::bucket(hash);
    const bool known = seen != nullptr && seen->load(std::memory_order_relaxed) == hash;
    if (!known && !ubsan_dynamic_type_matches<Traits>(object, type)) {
      return false;
    }
    if (!known && seen != nullptr) {
      seen->store(hash, std::memory_order_relaxed);
    }
#if defined(__clang__) || defined(__GNUC__)
    __atomic_store_n(&__ubsan_vptr_type_cache[hash % ubsan_vptr_cache_size], hash, __ATOMIC_RELAXED);
#endif
    return true;
  }
}

} // namespace detail

/**
 * @brief A ready-made on/off switch for `Traits::enabled()`. Constant-initialized, so it is valid before any
 * constructor runs; starts off unless constructed with `true`. Lock-free and safe to flip from any CPU or interrupt.
 */
class ubsan_switch {
public:
  constexpr ubsan_switch() noexcept = default;
  constexpr explicit ubsan_switch(bool on) noexcept : on_(on) {}
  ubsan_switch(const ubsan_switch &) = delete;
  ubsan_switch &operator=(const ubsan_switch &) = delete;

  void enable() noexcept { on_.store(true, std::memory_order_release); }
  void disable() noexcept { on_.store(false, std::memory_order_release); }
  [[nodiscard]] bool enabled() const noexcept { return on_.load(std::memory_order_acquire); }

private:
  std::atomic<bool> on_{false};
};

/**
 * @brief The handler logic behind `STRUCTO_UBSAN_RUNTIME`: one function per check, taking the compiler's record,
 * its values, whether the check is fatal and the return address. Callable directly, e.g. from tests.
 */
template <typename Traits> class ubsan_runtime {
public:
  using raw_location = detail::ubsan_raw_location;

  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void add_overflow(detail::ubsan_overflow_data *d, std::uintptr_t lhs,
                                                  std::uintptr_t rhs, bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::add_overflow, fatal, &d->loc, d, {lhs, rhs, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void sub_overflow(detail::ubsan_overflow_data *d, std::uintptr_t lhs,
                                                  std::uintptr_t rhs, bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::sub_overflow, fatal, &d->loc, d, {lhs, rhs, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void mul_overflow(detail::ubsan_overflow_data *d, std::uintptr_t lhs,
                                                  std::uintptr_t rhs, bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::mul_overflow, fatal, &d->loc, d, {lhs, rhs, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void negate_overflow(detail::ubsan_overflow_data *d, std::uintptr_t value, bool fatal,
                                                     std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::negate_overflow, fatal, &d->loc, d, {value, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void divrem_overflow(detail::ubsan_overflow_data *d, std::uintptr_t lhs,
                                                     std::uintptr_t rhs, bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::divrem_overflow, fatal, &d->loc, d, {lhs, rhs, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void shift_out_of_bounds(detail::ubsan_shift_data *d, std::uintptr_t lhs,
                                                         std::uintptr_t rhs, bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::shift_out_of_bounds, fatal, &d->loc, d, {lhs, rhs, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void out_of_bounds(detail::ubsan_out_of_bounds_data *d, std::uintptr_t index,
                                                   bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::out_of_bounds, fatal, &d->loc, d, {index, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void type_mismatch(detail::ubsan_type_mismatch_data *d, std::uintptr_t pointer,
                                                   bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::type_mismatch, fatal, &d->loc, d, {pointer, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void alignment_assumption(detail::ubsan_alignment_assumption_data *d,
                                                          std::uintptr_t pointer, std::uintptr_t alignment,
                                                          std::uintptr_t offset, bool fatal,
                                                          std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::alignment_assumption, fatal, &d->loc, d, {pointer, alignment, offset}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void return_alignment_assumption(detail::ubsan_return_alignment_assumption_data *d,
                                                                 raw_location *loc, std::uintptr_t pointer,
                                                                 std::uintptr_t alignment, std::uintptr_t offset,
                                                                 bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::return_alignment_assumption, fatal, loc, d, {pointer, alignment, offset}, ret);
    }
  }
  /** @brief No record: Clang passes nothing for `-fsanitize=local-bounds`, so only the address identifies it. */
  STRUCTO_RT_NO_SANITIZE static void local_out_of_bounds(bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("local_out_of_bounds has no record or location, and its values are all zero") {
      dispatch(ubsan_check::local_out_of_bounds, fatal, nullptr, nullptr, {0, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void pointer_overflow(detail::ubsan_location_data *d, std::uintptr_t base,
                                                      std::uintptr_t result, bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::pointer_overflow, fatal, &d->loc, d, {base, result, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void builtin_unreachable(detail::ubsan_location_data *d, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::builtin_unreachable, true, &d->loc, d, {0, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void missing_return(detail::ubsan_location_data *d, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::missing_return, true, &d->loc, d, {0, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void vla_bound_not_positive(detail::ubsan_typed_data *d, std::uintptr_t bound,
                                                            bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::vla_bound_not_positive, fatal, &d->loc, d, {bound, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void float_cast_overflow(detail::ubsan_float_cast_data *d, std::uintptr_t from,
                                                         bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::float_cast_overflow, fatal, &d->loc, d, {from, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void load_invalid_value(detail::ubsan_typed_data *d, std::uintptr_t value, bool fatal,
                                                        std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::load_invalid_value, fatal, &d->loc, d, {value, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void implicit_conversion(detail::ubsan_implicit_conversion_data *d, std::uintptr_t src,
                                                         std::uintptr_t dst, bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::implicit_conversion, fatal, &d->loc, d, {src, dst, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void invalid_builtin(detail::ubsan_invalid_builtin_data *d, bool fatal,
                                                     std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::invalid_builtin, fatal, &d->loc, d, {0, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void nonnull_return(detail::ubsan_nonnull_return_data *d, raw_location *loc, bool fatal,
                                                    std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::nonnull_return, fatal, loc, d, {0, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void nullability_return(detail::ubsan_nonnull_return_data *d, raw_location *loc,
                                                        bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::nullability_return, fatal, loc, d, {0, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void nonnull_arg(detail::ubsan_nonnull_arg_data *d, bool fatal,
                                                 std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::nonnull_arg, fatal, &d->loc, d, {0, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void nullability_arg(detail::ubsan_nonnull_arg_data *d, bool fatal,
                                                     std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::nullability_arg, fatal, &d->loc, d, {0, 0, 0}, ret);
    }
  }
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void function_type_mismatch(detail::ubsan_typed_data *d, std::uintptr_t function,
                                                            bool fatal, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      dispatch(ubsan_check::function_type_mismatch, fatal, &d->loc, d, {function, 0, 0}, ret);
    }
  }

  /**
   * @brief `-fsanitize=vptr` slow path (`STRUCTO_UBSAN_VPTR_RUNTIME`): checks @p pointer's dynamic type against
   * the record's static type by walking the Itanium RTTI, and reports only a real mismatch.
   */
  RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)")
  STRUCTO_RT_NO_SANITIZE static void dynamic_type_cache_miss(detail::ubsan_dynamic_type_cache_miss_data *d,
                                                             std::uintptr_t pointer, std::uintptr_t hash, bool fatal,
                                                             std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("d (and loc, where given) are the compiler's records for the failing check site (static storage)") {
      if (detail::ubsan_vptr_check<Traits>(pointer, d->type_info, hash)) {
        return;
      }
      const detail::ubsan_dynamic_type actual = detail::ubsan_dynamic_type_of<Traits>(pointer);
      dispatch(
          ubsan_check::dynamic_type_mismatch, fatal, &d->loc, d,
          {pointer, reinterpret_cast<std::uintptr_t>(actual.most_derived), static_cast<std::uintptr_t>(actual.offset)},
          ret);
    }
  }

  /** @brief A `-fsanitize-minimal-runtime` handler: only the check and the address are known. */
  STRUCTO_RT_NO_SANITIZE static void minimal(ubsan_check check, bool fatal, std::uintptr_t ret) noexcept {
    // Clang only has recoverable minimal handlers for these, but returning from them is undefined.
    fatal = fatal || check == ubsan_check::builtin_unreachable || check == ubsan_check::missing_return;
    if (!fatal && !enabled()) {
      return;
    }
    ubsan_report r{};
    r.check = check;
    r.fatal = fatal;
    r.minimal = true;
    r.return_address = ret;
    deliver(r);
  }

private:
  /** @brief Takes the report for @p loc: false when it was already reported (compiler-rt's de-duplication). */
  RELOCO_UNSAFE("loc is the compiler's location record for a check site")
  STRUCTO_RT_NO_SANITIZE static bool claim(raw_location *loc, std::uint32_t &column) noexcept {
    RELOCO_UNSAFE("loc is the compiler's location record for a check site") {
#if defined(__clang__) || defined(__GNUC__)
      column = __atomic_exchange_n(&loc->column, ~std::uint32_t{0}, __ATOMIC_RELAXED);
#else
      column = loc->column;
      loc->column = ~std::uint32_t{0};
#endif
      return column != ~std::uint32_t{0};
    }
  }

  RELOCO_UNSAFE("loc is null or the compiler's location record for the site; data and values are its record and "
                "handles for check")
  STRUCTO_RT_NO_SANITIZE static void dispatch(ubsan_check check, bool fatal, raw_location *loc, const void *data,
                                              reloco::array<std::uintptr_t, 3> values, std::uintptr_t ret) noexcept {
    RELOCO_UNSAFE("loc is null or the compiler's location record for the site; data and values are its record and "
                  "handles for check") {
      // While reporting is inhibited, recoverable checks return without claiming their location, so they still report
      // once enabled again; fatal ones still halt (their handlers must not return).
      if (!fatal && !enabled()) {
        return;
      }
      ubsan_report r{};
      r.check = check;
      r.fatal = fatal;
      r.return_address = ret;
      r.payload = detail::ubsan_payload(check, data, values);
      if (loc != nullptr) {
        std::uint32_t column = 0;
        if (fatal) {
          column = loc->column;
        } else if (!claim(loc, column)) {
          return;
        }
        r.location = detail::ubsan_public_location(*loc, column);
      }
      deliver(r);
    }
  }

  STRUCTO_RT_NO_SANITIZE static bool enabled() noexcept {
    if constexpr (detail::ubsan_has_enabled<Traits>::value) {
      return static_cast<bool>(Traits::enabled());
    } else {
      return true;
    }
  }

  STRUCTO_RT_NO_SANITIZE static void deliver(const ubsan_report &r) noexcept {
    if (!r.fatal || enabled()) {
      Traits::report(r);
    }
    if (r.fatal) {
      if constexpr (detail::ubsan_has_halt<Traits>::value) {
        Traits::halt(r);
      }
#if defined(__clang__) || defined(__GNUC__)
      __builtin_trap();
#endif
    }
  }
};

namespace detail {

// Decodes the compiler's value handles: integers and floats no wider than a pointer are stored in the handle itself,
// wider ones behind it.
RELOCO_UNSAFE("callers pass an integer type descriptor the compiler emitted")
STRUCTO_RT_NO_SANITIZE inline unsigned ubsan_int_bits(const ubsan_type_descriptor *t) noexcept {
  RELOCO_UNSAFE("callers pass an integer type descriptor the compiler emitted") { return 1U << (t->info >> 1); }
}

RELOCO_UNSAFE("callers pass null or a type descriptor the compiler emitted")
STRUCTO_RT_NO_SANITIZE inline bool ubsan_is_signed(const ubsan_type_descriptor *t) noexcept {
  RELOCO_UNSAFE("callers pass null or a type descriptor the compiler emitted") {
    return t != nullptr && t->kind == 0 && (t->info & 1U) != 0;
  }
}

/** @brief Reads @p bytes (at most 8) of native-order memory as an unsigned integer. */
RELOCO_UNSAFE("callers pass p readable for bytes (1, 2, 4 or 8) bytes")
STRUCTO_RT_NO_SANITIZE inline std::uint64_t ubsan_read_bytes(const void *p, std::size_t bytes) noexcept {
  RELOCO_UNSAFE("callers pass p readable for bytes (1, 2, 4 or 8) bytes") {
    if (bytes == 8) {
      std::uint64_t v = 0;
      __builtin_memcpy(&v, p, 8);
      return v;
    }
    if (bytes == 4) {
      std::uint32_t v = 0;
      __builtin_memcpy(&v, p, 4);
      return v;
    }
    if (bytes == 2) {
      std::uint16_t v = 0;
      __builtin_memcpy(&v, p, 2);
      return v;
    }
    std::uint8_t v = 0;
    __builtin_memcpy(&v, p, 1);
    return v;
  }
}

/** @brief An integer value as signed or unsigned 64 bits; `fits` is false for a 128-bit value outside that range. */
struct ubsan_int_value {
  bool is_signed;
  bool fits;
  std::int64_t s;
  std::uint64_t u;
  std::uint64_t high; ///< 128-bit values: the upper half.
};

RELOCO_UNSAFE("callers pass an integer type descriptor and its handler value handle: a pointer to the value when it is "
              "wider than a pointer")
STRUCTO_RT_NO_SANITIZE inline ubsan_int_value ubsan_decode_int(const ubsan_type_descriptor *t,
                                                               std::uintptr_t handle) noexcept {
  RELOCO_UNSAFE("callers pass an integer type descriptor and its handler value handle: a pointer to the value when it "
                "is wider than a pointer") {
    const unsigned bits = ubsan_int_bits(t);
    const bool is_signed = (t->info & 1U) != 0;
    ubsan_int_value v{is_signed, true, 0, 0, 0};
    std::uint64_t raw = 0;
    if (bits <= sizeof(std::uintptr_t) * 8) {
      raw = static_cast<std::uint64_t>(handle);
    } else if (bits == 64) {
      raw = ubsan_read_bytes(reinterpret_cast<const void *>(handle), 8);
    } else if (bits == 128) {
      const auto *p = reinterpret_cast<const unsigned char *>(handle);
      const std::uint64_t first = ubsan_read_bytes(p, 8);
      const std::uint64_t second = ubsan_read_bytes(p + 8, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
      raw = second;
      v.high = first;
#else
      raw = first;
      v.high = second;
#endif
      const bool low_negative = (raw >> 63) != 0;
      v.fits = is_signed ? (v.high == (low_negative ? ~std::uint64_t{0} : 0)) : v.high == 0;
    } else {
      v.fits = false;
    }
    if (bits < 64) {
      const unsigned extra = 64 - bits;
      raw = is_signed ? static_cast<std::uint64_t>(static_cast<std::int64_t>(raw << extra) >> extra)
                      : (raw << extra) >> extra;
    }
    v.u = raw;
    v.s = static_cast<std::int64_t>(raw);
    return v;
  }
}

RELOCO_UNSAFE("callers pass null or a type descriptor and its handler value handle: a pointer to the value when it is "
              "wider than a pointer")
STRUCTO_RT_NO_SANITIZE inline void ubsan_write_value(const microfmt::sink &out, const ubsan_type_descriptor *t,
                                                     std::uintptr_t handle) noexcept {
  RELOCO_UNSAFE("callers pass null or a type descriptor and its handler value handle: a pointer to the value when it "
                "is wider than a pointer") {
    if (t != nullptr && t->kind == 0) {
      const ubsan_int_value v = ubsan_decode_int(t, handle);
      if (!v.fits) {
        out.write("0x");
        microfmt::detail::format_unsigned<microfmt::detail::radix::hex>(out, v.high, false, 0);
        microfmt::detail::format_unsigned<microfmt::detail::radix::hex>(out, v.u, false, 16);
      } else if (v.is_signed) {
        microfmt::detail::format_signed(out, v.s);
      } else {
        microfmt::detail::format_unsigned<microfmt::detail::radix::decimal>(out, v.u, false, 0);
      }
      return;
    }
    if (t != nullptr && t->kind == 1) {
      const unsigned bits = t->info;
      if (bits == 16 || bits == 32 || bits == 64) {
        // Inline floats are the handle's low-order bits on either byte order (as compiler-rt reads them).
        const std::uint64_t raw =
            bits <= sizeof(std::uintptr_t) * 8
                ? static_cast<std::uint64_t>(handle) & (bits == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1)
                : ubsan_read_bytes(reinterpret_cast<const void *>(handle), bits / 8);
        out.write("0x");
        microfmt::detail::format_unsigned<microfmt::detail::radix::hex>(out, raw, false, static_cast<int>(bits / 4));
        out.write(" (bits of a ");
        microfmt::detail::format_unsigned<microfmt::detail::radix::decimal>(out, bits, false, 0);
        out.write("-bit float)");
        return;
      }
      out.write("<");
      microfmt::detail::format_unsigned<microfmt::detail::radix::decimal>(out, bits, false, 0);
      out.write("-bit float>");
      return;
    }
    out.write("<value 0x");
    microfmt::detail::format_unsigned<microfmt::detail::radix::hex>(out, handle, false, 0);
    out.put('>');
  }
}

RELOCO_UNSAFE("callers pass null or a type descriptor and its handler value handle: a pointer to the value when it is "
              "wider than a pointer")
STRUCTO_RT_NO_SANITIZE inline bool ubsan_is_negative(const ubsan_type_descriptor *t, std::uintptr_t handle) noexcept {
  RELOCO_UNSAFE("callers pass null or a type descriptor and its handler value handle: a pointer to the value when it "
                "is wider than a pointer") {
    if (!ubsan_is_signed(t)) {
      return false;
    }
    const ubsan_int_value v = ubsan_decode_int(t, handle);
    return v.fits ? v.s < 0 : (v.high >> 63) != 0;
  }
}

STRUCTO_RT_NO_SANITIZE inline void ubsan_write_address(const microfmt::sink &out, std::uintptr_t address) noexcept {
  out.write("0x");
  microfmt::detail::format_unsigned<microfmt::detail::radix::hex>(out, address, false, 0);
}

/** @brief compiler-rt's `TypeCheckKinds`: what the program was doing with the pointer. */
STRUCTO_RT_NO_SANITIZE inline microfmt::string_view ubsan_type_check_kind(unsigned char kind) noexcept {
  static constexpr reloco::array<microfmt::string_view, 12> kinds = {"load of",
                                                                     "store to",
                                                                     "reference binding to",
                                                                     "member access within",
                                                                     "member call on",
                                                                     "constructor call on",
                                                                     "downcast of",
                                                                     "downcast of",
                                                                     "upcast of",
                                                                     "cast to virtual base of",
                                                                     "_Nonnull binding to",
                                                                     "dynamic operation on"};
  return kind < kinds.size() ? kinds[kind] : microfmt::string_view("access of");
}

template <typename D, typename = void> struct ubsan_has_format_type : std::false_type {};
template <typename D>
struct ubsan_has_format_type<
    D, std::void_t<decltype(D::format_type(microfmt::string_view{}, std::declval<const microfmt::sink &>()))>>
    : std::true_type {};

/**
 * @brief Writes a `type_info` (Itanium-mangled) class name the way compiler-rt shows it, `'ns::Derived'`, using
 * microfmt's demangler (raw mangled name when it cannot parse it, or with a microfmt without `format_type`).
 */
template <typename Demangler = microfmt::itanium_demangler>
RELOCO_UNSAFE("callers pass null or a NUL-terminated mangled name")
STRUCTO_RT_NO_SANITIZE void ubsan_write_class_name(const microfmt::sink &out, const char *mangled) noexcept {
  if (mangled == nullptr) {
    out.write("<unknown type>");
    return;
  }
  out.put('\'');
  if constexpr (ubsan_has_format_type<Demangler>::value) {
    RELOCO_UNSAFE("the compiler's names are NUL-terminated constants") {
      Demangler::format_type(microfmt::string_view(mangled), out);
    }
  } else {
    RELOCO_UNSAFE("the compiler's names are NUL-terminated constants") { out.write(microfmt::string_view(mangled)); }
  }
  out.put('\'');
}

STRUCTO_RT_NO_SANITIZE inline void ubsan_write_message(const microfmt::sink &out, const ubsan_report &r) noexcept {
  if (r.payload.empty()) {
    out.write(ubsan_check_name(r.check));
    return;
  }
  // Decoded by the payload's own check: the record is that check's.
  const ubsan_check check = r.payload.check();
  const void *data = r.payload.data();
  const auto &v = r.payload.values();
  RELOCO_UNSAFE("the payload holds the compiler's record and value handles for its own check (its constructor "
                "requires it), and each case reads them as that check's") {
    switch (check) {
    case ubsan_check::add_overflow:
    case ubsan_check::sub_overflow:
    case ubsan_check::mul_overflow: {
      const auto *d = static_cast<const ubsan_overflow_data *>(data);
      out.write(ubsan_is_signed(d->type) ? "signed integer overflow: " : "unsigned integer overflow: ");
      ubsan_write_value(out, d->type, v[0]);
      out.write(check == ubsan_check::add_overflow ? " + " : check == ubsan_check::sub_overflow ? " - " : " * ");
      ubsan_write_value(out, d->type, v[1]);
      out.write(" cannot be represented in type ");
      out.write(ubsan_type_name(d->type));
      return;
    }
    case ubsan_check::negate_overflow: {
      const auto *d = static_cast<const ubsan_overflow_data *>(data);
      out.write("negation of ");
      ubsan_write_value(out, d->type, v[0]);
      out.write(" cannot be represented in type ");
      out.write(ubsan_type_name(d->type));
      if (ubsan_is_signed(d->type)) {
        out.write("; cast to an unsigned type to negate this value to itself");
      }
      return;
    }
    case ubsan_check::divrem_overflow: {
      const auto *d = static_cast<const ubsan_overflow_data *>(data);
      const bool rhs_zero = d->type != nullptr && d->type->kind == 0 && ubsan_decode_int(d->type, v[1]).u == 0 &&
                            ubsan_decode_int(d->type, v[1]).high == 0;
      if (rhs_zero || d->type == nullptr || d->type->kind != 0) {
        out.write("division by zero");
        return;
      }
      out.write("division of ");
      ubsan_write_value(out, d->type, v[0]);
      out.write(" by -1 cannot be represented in type ");
      out.write(ubsan_type_name(d->type));
      return;
    }
    case ubsan_check::shift_out_of_bounds: {
      const auto *d = static_cast<const ubsan_shift_data *>(data);
      const ubsan_int_value rhs = ubsan_decode_int(d->rhs_type, v[1]);
      if (ubsan_is_negative(d->rhs_type, v[1])) {
        out.write("shift exponent ");
        ubsan_write_value(out, d->rhs_type, v[1]);
        out.write(" is negative");
      } else if (!rhs.fits || rhs.u >= ubsan_int_bits(d->lhs_type)) {
        out.write("shift exponent ");
        ubsan_write_value(out, d->rhs_type, v[1]);
        out.write(" is too large for ");
        microfmt::detail::format_unsigned<microfmt::detail::radix::decimal>(out, ubsan_int_bits(d->lhs_type), false, 0);
        out.write("-bit type ");
        out.write(ubsan_type_name(d->lhs_type));
      } else if (ubsan_is_negative(d->lhs_type, v[0])) {
        out.write("left shift of negative value ");
        ubsan_write_value(out, d->lhs_type, v[0]);
      } else {
        out.write("left shift of ");
        ubsan_write_value(out, d->lhs_type, v[0]);
        out.write(" by ");
        ubsan_write_value(out, d->rhs_type, v[1]);
        out.write(" places cannot be represented in type ");
        out.write(ubsan_type_name(d->lhs_type));
      }
      return;
    }
    case ubsan_check::out_of_bounds: {
      const auto *d = static_cast<const ubsan_out_of_bounds_data *>(data);
      out.write("index ");
      ubsan_write_value(out, d->index_type, v[0]);
      out.write(" out of bounds for type ");
      out.write(ubsan_type_name(d->array_type));
      return;
    }
    case ubsan_check::type_mismatch: {
      const auto *d = static_cast<const ubsan_type_mismatch_data *>(data);
      const microfmt::string_view what = ubsan_type_check_kind(d->type_check_kind);
      const std::uintptr_t alignment = std::uintptr_t{1} << d->log_alignment;
      out.write(what);
      if (v[0] == 0) {
        out.write(" null pointer of type ");
      } else if ((v[0] & (alignment - 1)) != 0) {
        out.write(" misaligned address ");
        ubsan_write_address(out, v[0]);
        out.write(" for type ");
        out.write(ubsan_type_name(d->type));
        out.write(", which requires ");
        microfmt::detail::format_unsigned<microfmt::detail::radix::decimal>(out, alignment, false, 0);
        out.write(" byte alignment");
        return;
      } else {
        out.write(" address ");
        ubsan_write_address(out, v[0]);
        out.write(" with insufficient space for an object of type ");
      }
      out.write(ubsan_type_name(d->type));
      return;
    }
    case ubsan_check::alignment_assumption:
    case ubsan_check::return_alignment_assumption: {
      const ubsan_type_descriptor *type = nullptr;
      const ubsan_raw_location *assumed_at = nullptr;
      if (check == ubsan_check::alignment_assumption) {
        const auto *d = static_cast<const ubsan_alignment_assumption_data *>(data);
        type = d->type;
        assumed_at = &d->assumption_loc;
      } else {
        const auto *d = static_cast<const ubsan_return_alignment_assumption_data *>(data);
        type = d->type;
        assumed_at = &d->attr_loc;
      }
      out.write("assumption of ");
      microfmt::detail::format_unsigned<microfmt::detail::radix::decimal>(out, v[1], false, 0);
      out.write(" byte alignment");
      if (v[2] != 0) {
        out.write(" (with offset of ");
        microfmt::detail::format_unsigned<microfmt::detail::radix::decimal>(out, v[2], false, 0);
        out.write(" byte)");
      }
      out.write(" for pointer of type ");
      out.write(ubsan_type_name(type));
      out.write(" failed: address ");
      ubsan_write_address(out, v[0]);
      if (assumed_at->file != nullptr) {
        out.write(" (assumption specified at ");
        out.write(microfmt::string_view(assumed_at->file));
        out.put(':');
        microfmt::detail::format_unsigned<microfmt::detail::radix::decimal>(out, assumed_at->line, false, 0);
        out.put(':');
        microfmt::detail::format_unsigned<microfmt::detail::radix::decimal>(out, assumed_at->column, false, 0);
        out.put(')');
      }
      return;
    }
    case ubsan_check::pointer_overflow:
      if (v[0] == 0 && v[1] == 0) {
        out.write("applying zero offset to null pointer");
      } else if (v[0] == 0) {
        out.write("applying non-zero offset ");
        ubsan_write_address(out, v[1]);
        out.write(" to null pointer");
      } else if (v[1] == 0) {
        out.write("applying non-zero offset to non-null pointer ");
        ubsan_write_address(out, v[0]);
        out.write(" produced null pointer");
      } else {
        out.write("pointer index expression with base ");
        ubsan_write_address(out, v[0]);
        out.write(" overflowed to ");
        ubsan_write_address(out, v[1]);
      }
      return;
    case ubsan_check::builtin_unreachable:
      out.write("execution reached an unreachable program point");
      return;
    case ubsan_check::missing_return:
      out.write("execution reached the end of a value-returning function without returning a value");
      return;
    case ubsan_check::vla_bound_not_positive: {
      const auto *d = static_cast<const ubsan_typed_data *>(data);
      out.write("variable length array bound evaluates to non-positive value ");
      ubsan_write_value(out, d->type, v[0]);
      return;
    }
    case ubsan_check::float_cast_overflow: {
      const auto *d = static_cast<const ubsan_float_cast_data *>(data);
      ubsan_write_value(out, d->from_type, v[0]);
      out.write(" is outside the range of representable values of type ");
      out.write(ubsan_type_name(d->to_type));
      return;
    }
    case ubsan_check::load_invalid_value: {
      const auto *d = static_cast<const ubsan_typed_data *>(data);
      out.write("load of value ");
      ubsan_write_value(out, d->type, v[0]);
      out.write(", which is not a valid value for type ");
      out.write(ubsan_type_name(d->type));
      return;
    }
    case ubsan_check::implicit_conversion: {
      const auto *d = static_cast<const ubsan_implicit_conversion_data *>(data);
      out.write("implicit conversion from type ");
      out.write(ubsan_type_name(d->from_type));
      out.write(" of value ");
      ubsan_write_value(out, d->from_type, v[0]);
      out.write(" to type ");
      out.write(ubsan_type_name(d->to_type));
      out.write(" changed the value to ");
      ubsan_write_value(out, d->to_type, v[1]);
      out.write(d->kind == 3 ? " (sign change)" : d->kind == 4 ? " (truncation or sign change)" : " (truncation)");
      return;
    }
    case ubsan_check::invalid_builtin: {
      const auto *d = static_cast<const ubsan_invalid_builtin_data *>(data);
      out.write(d->kind == 0   ? "passing zero to ctz(), which is not a valid argument"
                : d->kind == 1 ? "passing zero to clz(), which is not a valid argument"
                               : "assumption is violated during execution");
      return;
    }
    case ubsan_check::nonnull_return:
      out.write("null pointer returned from function declared to never return null");
      return;
    case ubsan_check::nullability_return:
      out.write("null pointer returned from function declared to never return null (_Nonnull)");
      return;
    case ubsan_check::nonnull_arg:
    case ubsan_check::nullability_arg: {
      const auto *d = static_cast<const ubsan_nonnull_arg_data *>(data);
      out.write("null pointer passed as argument ");
      microfmt::detail::format_signed(out, d->arg_index);
      out.write(check == ubsan_check::nonnull_arg ? ", which is declared to never be null"
                                                  : ", which is declared to never be null (_Nonnull)");
      return;
    }
    case ubsan_check::function_type_mismatch: {
      const auto *d = static_cast<const ubsan_typed_data *>(data);
      out.write("call to function ");
      ubsan_write_address(out, v[0]);
      out.write(" through pointer to incorrect function type ");
      out.write(ubsan_type_name(d->type));
      return;
    }
    case ubsan_check::local_out_of_bounds:
      out.write("access out of bounds");
      return;
    case ubsan_check::dynamic_type_mismatch: {
      const auto *d = static_cast<const ubsan_dynamic_type_cache_miss_data *>(data);
      const auto offset = static_cast<std::intptr_t>(v[2]);
      out.write(ubsan_type_check_kind(d->type_check_kind));
      out.write(" address ");
      ubsan_write_address(out, v[0]);
      out.write(" which does not point to an object of type ");
      out.write(ubsan_type_name(d->type));
      if (v[1] == 0) {
        out.write(offset != 0 ? "; object has a possibly invalid vptr: abs(offset to top) too big"
                              : "; object has invalid vptr");
      } else if (offset == 0) {
        out.write("; object is of type ");
        ubsan_write_class_name(out, reinterpret_cast<const char *>(v[1]));
      } else {
        out.write("; object is base class subobject at offset ");
        microfmt::detail::format_signed(out, offset);
        out.write(" within object of type ");
        ubsan_write_class_name(out, reinterpret_cast<const char *>(v[1]));
      }
      return;
    }
    case ubsan_check::invalid_objc_cast:
    case ubsan_check::cfi_check_fail:
      break;
    }
  }
  out.write(ubsan_check_name(check));
}

} // namespace detail

} // namespace structo::rt

namespace microfmt {

/**
 * @brief `file:line:col: runtime error: <message>`; without a source location (minimal runtime, local-bounds)
 * `runtime error: <message or check> at pc 0x...`.
 */
template <> struct formatter<structo::rt::ubsan_report> {
  constexpr void parse(format_parse_context &) noexcept {}

  STRUCTO_RT_NO_SANITIZE void format(const structo::rt::ubsan_report &r, const sink &out) const noexcept {
    if (r.minimal) {
      out.write("runtime error: ");
      out.write(structo::rt::ubsan_check_name(r.check));
      out.write(" at pc ");
      structo::rt::detail::ubsan_write_address(out, r.return_address);
      return;
    }
    if (r.location.file.empty()) {
      // No source location (local-bounds): identify the site by address instead.
      out.write("runtime error: ");
      structo::rt::detail::ubsan_write_message(out, r);
      out.write(" at pc ");
      structo::rt::detail::ubsan_write_address(out, r.return_address);
      return;
    }
    out.write(r.location.file);
    out.put(':');
    detail::format_unsigned<detail::radix::decimal>(out, r.location.line, false, 0);
    out.put(':');
    detail::format_unsigned<detail::radix::decimal>(out, r.location.column, false, 0);
    out.write(": runtime error: ");
    structo::rt::detail::ubsan_write_message(out, r);
  }
};

} // namespace microfmt

// ============================================================================
// Handler definitions: expand in exactly one translation unit
// ============================================================================

#if defined(__clang__) || defined(__GNUC__)

#define STRUCTO_DETAIL_UBSAN_ENTRY __attribute__((used, noinline)) STRUCTO_RT_NO_SANITIZE
#define STRUCTO_DETAIL_UBSAN_RET reinterpret_cast<::std::uintptr_t>(__builtin_return_address(0))
#define STRUCTO_DETAIL_UBSAN_D(T) ::structo::rt::detail::T
// The compiler calls the handlers (Rust's `unsafe extern "C" fn`), passing the record it emitted for the site.
#define STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER                                                                        \
  RELOCO_UNSAFE_ATTR("a compiler ABI symbol, defined once in the image")                                               \
  RELOCO_UNSAFE("only the compiler's instrumentation calls this, with its own records for the failing site")
#define STRUCTO_DETAIL_UBSAN_CALL RELOCO_UNSAFE("the record is the compiler's own, for the failing site")

// Recoverable handler plus its `_abort` twin, with 0-3 value arguments.
#define STRUCTO_DETAIL_UBSAN_H0(Traits, name, method, DataT)                                                           \
  extern "C" STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void __ubsan_handle_##name(            \
      DataT *data) {                                                                                                   \
    STRUCTO_DETAIL_UBSAN_CALL { ::structo::rt::ubsan_runtime<Traits>::method(data, false, STRUCTO_DETAIL_UBSAN_RET); } \
  }                                                                                                                    \
  extern "C" [[noreturn]] STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                      \
  __ubsan_handle_##name##_abort(DataT *data) {                                                                         \
    STRUCTO_DETAIL_UBSAN_CALL { ::structo::rt::ubsan_runtime<Traits>::method(data, true, STRUCTO_DETAIL_UBSAN_RET); }  \
    __builtin_trap();                                                                                                  \
  }
#define STRUCTO_DETAIL_UBSAN_H1(Traits, name, method, DataT)                                                           \
  extern "C" STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void __ubsan_handle_##name(            \
      DataT *data, ::std::uintptr_t a) {                                                                               \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::method(data, a, false, STRUCTO_DETAIL_UBSAN_RET);                          \
    }                                                                                                                  \
  }                                                                                                                    \
  extern "C" [[noreturn]] STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                      \
  __ubsan_handle_##name##_abort(DataT *data, ::std::uintptr_t a) {                                                     \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::method(data, a, true, STRUCTO_DETAIL_UBSAN_RET);                           \
    }                                                                                                                  \
    __builtin_trap();                                                                                                  \
  }
#define STRUCTO_DETAIL_UBSAN_H2(Traits, name, method, DataT)                                                           \
  extern "C" STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void __ubsan_handle_##name(            \
      DataT *data, ::std::uintptr_t a, ::std::uintptr_t b) {                                                           \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::method(data, a, b, false, STRUCTO_DETAIL_UBSAN_RET);                       \
    }                                                                                                                  \
  }                                                                                                                    \
  extern "C" [[noreturn]] STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                      \
  __ubsan_handle_##name##_abort(DataT *data, ::std::uintptr_t a, ::std::uintptr_t b) {                                 \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::method(data, a, b, true, STRUCTO_DETAIL_UBSAN_RET);                        \
    }                                                                                                                  \
    __builtin_trap();                                                                                                  \
  }
#define STRUCTO_DETAIL_UBSAN_H3(Traits, name, method, DataT)                                                           \
  extern "C" STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void __ubsan_handle_##name(            \
      DataT *data, ::std::uintptr_t a, ::std::uintptr_t b, ::std::uintptr_t c) {                                       \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::method(data, a, b, c, false, STRUCTO_DETAIL_UBSAN_RET);                    \
    }                                                                                                                  \
  }                                                                                                                    \
  extern "C" [[noreturn]] STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                      \
  __ubsan_handle_##name##_abort(DataT *data, ::std::uintptr_t a, ::std::uintptr_t b, ::std::uintptr_t c) {             \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::method(data, a, b, c, true, STRUCTO_DETAIL_UBSAN_RET);                     \
    }                                                                                                                  \
    __builtin_trap();                                                                                                  \
  }
#define STRUCTO_DETAIL_UBSAN_RETURN(Traits, name, method)                                                              \
  extern "C" STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void __ubsan_handle_##name(            \
      STRUCTO_DETAIL_UBSAN_D(ubsan_nonnull_return_data) * data, STRUCTO_DETAIL_UBSAN_D(ubsan_raw_location) * loc) {    \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::method(data, loc, false, STRUCTO_DETAIL_UBSAN_RET);                        \
    }                                                                                                                  \
  }                                                                                                                    \
  extern "C" [[noreturn]] STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                      \
  __ubsan_handle_##name##_abort(STRUCTO_DETAIL_UBSAN_D(ubsan_nonnull_return_data) * data,                              \
                                STRUCTO_DETAIL_UBSAN_D(ubsan_raw_location) * loc) {                                    \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::method(data, loc, true, STRUCTO_DETAIL_UBSAN_RET);                         \
    }                                                                                                                  \
    __builtin_trap();                                                                                                  \
  }
#define STRUCTO_DETAIL_UBSAN_RETURN_ALIGN(Traits)                                                                      \
  extern "C" STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                                   \
  __ubsan_handle_return_alignment_assumption(STRUCTO_DETAIL_UBSAN_D(ubsan_return_alignment_assumption_data) * data,    \
                                             STRUCTO_DETAIL_UBSAN_D(ubsan_raw_location) * loc, ::std::uintptr_t p,     \
                                             ::std::uintptr_t a, ::std::uintptr_t o) {                                 \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::return_alignment_assumption(data, loc, p, a, o, false,                     \
                                                                        STRUCTO_DETAIL_UBSAN_RET);                     \
    }                                                                                                                  \
  }                                                                                                                    \
  extern "C" [[noreturn]] STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                      \
  __ubsan_handle_return_alignment_assumption_abort(                                                                    \
      STRUCTO_DETAIL_UBSAN_D(ubsan_return_alignment_assumption_data) * data,                                           \
      STRUCTO_DETAIL_UBSAN_D(ubsan_raw_location) * loc, ::std::uintptr_t p, ::std::uintptr_t a, ::std::uintptr_t o) {  \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::return_alignment_assumption(data, loc, p, a, o, true,                      \
                                                                        STRUCTO_DETAIL_UBSAN_RET);                     \
    }                                                                                                                  \
    __builtin_trap();                                                                                                  \
  }
#define STRUCTO_DETAIL_UBSAN_LOCAL_BOUNDS(Traits)                                                                      \
  extern "C" STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                                   \
  __ubsan_handle_local_out_of_bounds() {                                                                               \
    ::structo::rt::ubsan_runtime<Traits>::local_out_of_bounds(false, STRUCTO_DETAIL_UBSAN_RET);                        \
  }                                                                                                                    \
  extern "C" [[noreturn]] STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                      \
  __ubsan_handle_local_out_of_bounds_abort() {                                                                         \
    ::structo::rt::ubsan_runtime<Traits>::local_out_of_bounds(true, STRUCTO_DETAIL_UBSAN_RET);                         \
    __builtin_trap();                                                                                                  \
  }
#define STRUCTO_DETAIL_UBSAN_FATAL(Traits, name, method)                                                               \
  extern "C" [[noreturn]] STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                      \
  __ubsan_handle_##name(STRUCTO_DETAIL_UBSAN_D(ubsan_location_data) * data) {                                          \
    STRUCTO_DETAIL_UBSAN_CALL { ::structo::rt::ubsan_runtime<Traits>::method(data, STRUCTO_DETAIL_UBSAN_RET); }        \
    __builtin_trap();                                                                                                  \
  }

/**
 * @brief Defines every `__ubsan_handle_*` (and `_abort`) function the compiler calls under `-fsanitize=undefined`,
 * routing each to `structo::rt::ubsan_runtime<Traits>`. Expand once, at namespace scope, in one translation unit
 * compiled without `-fsanitize=undefined`; see the file documentation for `Traits`.
 */
#define STRUCTO_UBSAN_RUNTIME(Traits)                                                                                  \
  STRUCTO_DETAIL_UBSAN_H2(Traits, add_overflow, add_overflow, STRUCTO_DETAIL_UBSAN_D(ubsan_overflow_data))             \
  STRUCTO_DETAIL_UBSAN_H2(Traits, sub_overflow, sub_overflow, STRUCTO_DETAIL_UBSAN_D(ubsan_overflow_data))             \
  STRUCTO_DETAIL_UBSAN_H2(Traits, mul_overflow, mul_overflow, STRUCTO_DETAIL_UBSAN_D(ubsan_overflow_data))             \
  STRUCTO_DETAIL_UBSAN_H1(Traits, negate_overflow, negate_overflow, STRUCTO_DETAIL_UBSAN_D(ubsan_overflow_data))       \
  STRUCTO_DETAIL_UBSAN_H2(Traits, divrem_overflow, divrem_overflow, STRUCTO_DETAIL_UBSAN_D(ubsan_overflow_data))       \
  STRUCTO_DETAIL_UBSAN_H2(Traits, shift_out_of_bounds, shift_out_of_bounds, STRUCTO_DETAIL_UBSAN_D(ubsan_shift_data))  \
  STRUCTO_DETAIL_UBSAN_H1(Traits, out_of_bounds, out_of_bounds, STRUCTO_DETAIL_UBSAN_D(ubsan_out_of_bounds_data))      \
  STRUCTO_DETAIL_UBSAN_H1(Traits, type_mismatch_v1, type_mismatch, STRUCTO_DETAIL_UBSAN_D(ubsan_type_mismatch_data))   \
  STRUCTO_DETAIL_UBSAN_H3(Traits, alignment_assumption, alignment_assumption,                                          \
                          STRUCTO_DETAIL_UBSAN_D(ubsan_alignment_assumption_data))                                     \
  STRUCTO_DETAIL_UBSAN_RETURN_ALIGN(Traits)                                                                            \
  STRUCTO_DETAIL_UBSAN_LOCAL_BOUNDS(Traits)                                                                            \
  STRUCTO_DETAIL_UBSAN_H2(Traits, pointer_overflow, pointer_overflow, STRUCTO_DETAIL_UBSAN_D(ubsan_location_data))     \
  STRUCTO_DETAIL_UBSAN_FATAL(Traits, builtin_unreachable, builtin_unreachable)                                         \
  STRUCTO_DETAIL_UBSAN_FATAL(Traits, missing_return, missing_return)                                                   \
  STRUCTO_DETAIL_UBSAN_H1(Traits, vla_bound_not_positive, vla_bound_not_positive,                                      \
                          STRUCTO_DETAIL_UBSAN_D(ubsan_typed_data))                                                    \
  STRUCTO_DETAIL_UBSAN_H1(Traits, float_cast_overflow, float_cast_overflow,                                            \
                          STRUCTO_DETAIL_UBSAN_D(ubsan_float_cast_data))                                               \
  STRUCTO_DETAIL_UBSAN_H1(Traits, load_invalid_value, load_invalid_value, STRUCTO_DETAIL_UBSAN_D(ubsan_typed_data))    \
  STRUCTO_DETAIL_UBSAN_H2(Traits, implicit_conversion, implicit_conversion,                                            \
                          STRUCTO_DETAIL_UBSAN_D(ubsan_implicit_conversion_data))                                      \
  STRUCTO_DETAIL_UBSAN_H0(Traits, invalid_builtin, invalid_builtin,                                                    \
                          STRUCTO_DETAIL_UBSAN_D(ubsan_invalid_builtin_data))                                          \
  STRUCTO_DETAIL_UBSAN_RETURN(Traits, nonnull_return_v1, nonnull_return)                                               \
  STRUCTO_DETAIL_UBSAN_RETURN(Traits, nullability_return_v1, nullability_return)                                       \
  STRUCTO_DETAIL_UBSAN_H0(Traits, nonnull_arg, nonnull_arg, STRUCTO_DETAIL_UBSAN_D(ubsan_nonnull_arg_data))            \
  STRUCTO_DETAIL_UBSAN_H0(Traits, nullability_arg, nullability_arg, STRUCTO_DETAIL_UBSAN_D(ubsan_nonnull_arg_data))    \
  STRUCTO_DETAIL_UBSAN_H1(Traits, function_type_mismatch, function_type_mismatch,                                      \
                          STRUCTO_DETAIL_UBSAN_D(ubsan_typed_data))

#if defined(__clang__) && (defined(__x86_64__) || defined(__aarch64__)) && defined(__has_cpp_attribute)
#if __has_cpp_attribute(clang::preserve_all)
// `-fsanitize-handler-preserve-all-regs`: recoverable handlers that save every register themselves, so the
// instrumented code need not spill around the call. Only x86-64 and AArch64, as in compiler-rt.
#define STRUCTO_DETAIL_UBSAN_MIN_PRESERVE(Traits, name, check)                                                         \
  extern "C" STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                                   \
  __ubsan_handle_##name##_minimal_preserve() [[clang::preserve_all]] {                                                 \
    ::structo::rt::ubsan_runtime<Traits>::minimal(::structo::rt::ubsan_check::check, false, STRUCTO_DETAIL_UBSAN_RET); \
  }
#endif
#endif
#ifndef STRUCTO_DETAIL_UBSAN_MIN_PRESERVE
#define STRUCTO_DETAIL_UBSAN_MIN_PRESERVE(Traits, name, check)
#endif

/**
 * @brief Defines `__ubsan_vptr_type_cache` and the `__ubsan_handle_dynamic_type_cache_miss` handlers that
 * `-fsanitize=vptr` needs (Clang, and GCC's `-fsanitize=vptr`; only with RTTI on, Itanium C++ ABI targets). Expand
 * next to `STRUCTO_UBSAN_RUNTIME(Traits)`. Optional `Traits::readable(std::uintptr_t address, std::size_t size)`
 * lets the RTTI walk reject a garbage vptr before dereferencing it; `STRUCTO_UBSAN_VPTR_SEEN_ENTRIES` sizes the
 * verified-type set.
 */
#define STRUCTO_UBSAN_VPTR_RUNTIME(Traits)                                                                             \
  extern "C" {                                                                                                         \
  RELOCO_UNSAFE_ATTR("a compiler ABI symbol, defined once in the image")                                               \
  RELOCO_UNSAFE("compiler ABI: instrumented code indexes it by hash modulo its size")                                  \
  __attribute__((used)) ::std::uintptr_t __ubsan_vptr_type_cache[::structo::rt::detail::ubsan_vptr_cache_size];        \
  }                                                                                                                    \
  extern "C" STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                                   \
  __ubsan_handle_dynamic_type_cache_miss(STRUCTO_DETAIL_UBSAN_D(ubsan_dynamic_type_cache_miss_data) * data,            \
                                         ::std::uintptr_t p, ::std::uintptr_t h) {                                     \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::dynamic_type_cache_miss(data, p, h, false, STRUCTO_DETAIL_UBSAN_RET);      \
    }                                                                                                                  \
  }                                                                                                                    \
  /* Returns when the type was right after all: only a real mismatch halts. */                                         \
  extern "C" STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                                   \
  __ubsan_handle_dynamic_type_cache_miss_abort(STRUCTO_DETAIL_UBSAN_D(ubsan_dynamic_type_cache_miss_data) * data,      \
                                               ::std::uintptr_t p, ::std::uintptr_t h) {                               \
    STRUCTO_DETAIL_UBSAN_CALL {                                                                                        \
      ::structo::rt::ubsan_runtime<Traits>::dynamic_type_cache_miss(data, p, h, true, STRUCTO_DETAIL_UBSAN_RET);       \
    }                                                                                                                  \
  }

#define STRUCTO_DETAIL_UBSAN_MIN_AS(Traits, name, check)                                                               \
  extern "C" STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                                   \
  __ubsan_handle_##name##_minimal() {                                                                                  \
    ::structo::rt::ubsan_runtime<Traits>::minimal(::structo::rt::ubsan_check::check, false, STRUCTO_DETAIL_UBSAN_RET); \
  }                                                                                                                    \
  extern "C" [[noreturn]] STRUCTO_DETAIL_UBSAN_CALLED_BY_COMPILER STRUCTO_DETAIL_UBSAN_ENTRY void                      \
  __ubsan_handle_##name##_minimal_abort() {                                                                            \
    ::structo::rt::ubsan_runtime<Traits>::minimal(::structo::rt::ubsan_check::check, true, STRUCTO_DETAIL_UBSAN_RET);  \
    __builtin_trap();                                                                                                  \
  }                                                                                                                    \
  STRUCTO_DETAIL_UBSAN_MIN_PRESERVE(Traits, name, check)
#define STRUCTO_DETAIL_UBSAN_MIN(Traits, name) STRUCTO_DETAIL_UBSAN_MIN_AS(Traits, name, name)

/**
 * @brief Defines the `__ubsan_handle_*_minimal` (and `_minimal_abort`, and on Clang x86-64/AArch64
 * `_minimal_preserve`) functions Clang calls under `-fsanitize-minimal-runtime`. Reports carry only the check and
 * the faulting address (`minimal == true`).
 */
#define STRUCTO_UBSAN_MINIMAL_RUNTIME(Traits)                                                                          \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, type_mismatch)                                                                      \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, alignment_assumption)                                                               \
  STRUCTO_DETAIL_UBSAN_MIN_AS(Traits, return_alignment_assumption, alignment_assumption)                               \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, add_overflow)                                                                       \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, sub_overflow)                                                                       \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, mul_overflow)                                                                       \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, negate_overflow)                                                                    \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, divrem_overflow)                                                                    \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, shift_out_of_bounds)                                                                \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, out_of_bounds)                                                                      \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, local_out_of_bounds)                                                                \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, builtin_unreachable)                                                                \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, missing_return)                                                                     \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, vla_bound_not_positive)                                                             \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, float_cast_overflow)                                                                \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, load_invalid_value)                                                                 \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, invalid_builtin)                                                                    \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, invalid_objc_cast)                                                                  \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, function_type_mismatch)                                                             \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, implicit_conversion)                                                                \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, nonnull_arg)                                                                        \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, nonnull_return)                                                                     \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, nullability_arg)                                                                    \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, nullability_return)                                                                 \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, pointer_overflow)                                                                   \
  STRUCTO_DETAIL_UBSAN_MIN(Traits, cfi_check_fail)

#else
// UBSan is a GCC/Clang feature; elsewhere the macros define nothing.
#define STRUCTO_UBSAN_RUNTIME(Traits)
#define STRUCTO_UBSAN_VPTR_RUNTIME(Traits)
#define STRUCTO_UBSAN_MINIMAL_RUNTIME(Traits)
#endif
