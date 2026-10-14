# The `.kif` language specification (version 1)

`.kif` ("kobj interface") is the declaration language of structo's kobj system.
A `.kif` file declares **interfaces** (sets of methods), **foreign classes** (existing C drivers a C++ class derives from) and carries verbatim C code. A later generator will turn it into a C++20 header and/or FreeBSD-compatible `_if.h`/`_if.c`; until then the
language is implemented by the front end in `kif/kiflang` (parser and checker) and the `kif-lsp` language server.
This document is the normative definition of the language.

Contents:

1. [Lexical structure](#1-lexical-structure)
2. [Grammar](#2-grammar)
3. [Declarations](#3-declarations)
   - 3.1 File level (`namespace`, `import`, `include`, `header`, `code`)
   - 3.2 `interface`
   - 3.3 `method`
   - 3.4 `foreign class`
4. [Types](#4-types)
5. [Names and generated symbols](#5-names-and-generated-symbols)
6. [Semantic rules (summary)](#6-semantic-rules-summary)
7. [Diagnostics](#7-diagnostics)
8. [Mapping to the backends](#8-mapping-to-the-backends)
9. [Complete example](#9-complete-example)
10. [Reserved for later](#10-reserved-for-later)

---

## 1. Lexical structure

1. A source file is UTF-8 text; only ASCII is allowed outside comments and verbatim blocks. Line ends are `\n` or
   `\r\n`.
2. **Whitespace** (space, tab, line end) separates tokens and is otherwise insignificant, except inside verbatim blocks.
3. **Comments** start with `#` and run to the end of the line. Inside verbatim blocks `#` is ordinary text.
4. **Identifiers** match `[a-z][a-z0-9_]*` (lowercase snake_case). Rationale: names become C identifiers and
   (upper-cased) C macros (`MMIO_READ`), so one case rule keeps both backends collision-free.
   Identifiers must not end with `_` or contain `__`.
5. **C identifiers** (symbols named in `default <symbol>`, `driver <symbol>`, C type names) follow C rules and are
   case-preserving; they are only checked lexically (`[A-Za-z_][A-Za-z0-9_]*`).
6. **Keywords** (reserved; cannot be used as names): `interface`, `method`, `static`, `default`, `cxx_only`, `self`,
   `softc`, `foreign`, `class`, `driver`, `implements`, `import`, `include`, `namespace`, `header`, `code`,
   `errno`, `version`, `register`, `block`, `generic` (reserved, section 10), `fn`, `ptr`, `cptr`, `span`, `result`, `cresult`, `ref`, `str`, and every built-in type name
   of section 4.
7. **String literals** `"..."` (no escapes; used only by `import`/`include`); `<...>` is accepted by `include`.
   `struct`, `union`, `enum` and `const` start C types and cannot be names either. `positive` and `negative` are
   special only after `errno`.
8. **Punctuation**: `{ } ( ) < > , : ; = - -> ::  *`. Integers (`5`, `0x10`, `1_000`) are only valid as an
   interface `version` and as enumerator values; an enumerator value may be preceded by `-`.
9. **Verbatim blocks** (`header { ... }`, `code { ... }`): the text between the opening `{` (end of its line) and the
   first line consisting only of `}` in column 1 is copied unchanged. Rationale: C code contains braces, so
   brace-matching would need a C lexer; a column-1 terminator is trivial and easy to implement in any tool.

## 2. Grammar

EBNF; `{x}` zero or more, `[x]` optional, `a | b` alternative, terminals in quotes.

```
file          = { item } ;
item          = namespace_decl | import_decl | include_decl | verbatim | interface | foreign_class
              | enum_decl | struct_decl ;

namespace_decl= "namespace" ident { "::" ident } ";" ;           (* at most once, C++ output only *)
import_decl   = "import" string ";" ;                             (* another .kif, resolved relative to this file *)
include_decl  = "include" ( string | "<" path ">" ) ";" ;         (* emitted as #include in generated headers *)
verbatim      = ( "header" | "code" ) "{" VERBATIM_TEXT "}" ;

interface     = "interface" ident { iface_clause } "{" { method } "}" ;
iface_clause  = "cxx_only" | "self" ctype | "softc" ctype
              | "errno" ( "positive" | "negative" ) | "version" integer ;

enum_decl     = "enum" ident [ ":" type ] "{" [ enumerator { "," enumerator } [ "," ] ] "}" ;
enumerator    = ident [ "=" [ "-" ] integer ] ;
struct_decl   = "struct" ident "{" field { field } "}" ;
field         = ident ":" type ";" ;
method        = [ "static" ] "method" ident "(" [ param { "," param } ] ")" "->" type [ default ] ";" ;
param         = ident ":" type ;
default       = "default" [ c_ident ] ;

foreign_class = "foreign" "class" ident "{" { foreign_member } "}" ;
foreign_member= "driver" c_ident ";" | "softc" ctype ";" | "implements" ident { "," ident } ";" ;

type          = builtin
              | "ptr" "<" type ">" | "cptr" "<" type ">"
              | "fn" "(" [ type { "," type } ] ")" "->" type
              | "span" "<" type ">" | "result" "<" type ">" | "ref" "<" ident ">" | "str"
              | "cresult" "<" ( "void" | "int" | "i32" ) ">"        (* method return type only *)
              | ctype ;                                           (* also a name of an enum or struct of the file *)
ctype         = [ "const" ] [ "struct" | "union" | "enum" ] c_ident { "*" } ;
builtin       = "void" | "bool" | "int" | "i8" | "i16" | "i32" | "i64" | "u8" | "u16" | "u32" | "u64"
              | "usize" | "isize" | "cstr" ;
```

`item`s may appear in any order, but a name must be declared before it is referenced (`implements` after the interface, `ref<X>` after `X`); `import` brings names in. A file may contain any number of each
item kind except `namespace`.

## 3. Declarations

### 3.1 File level

| Item | Meaning | Rationale |
| --- | --- | --- |
| `namespace a::b;` | Wraps the C++ output in `namespace a::b`. The C output ignores it (C has no namespaces; symbols are prefixed instead, section 5). | Keeps C++ names clean without leaking into the kernel's C namespace. |
| `import "x.kif";` | Makes the interfaces and foreign classes of `x.kif` visible. The generator does **not** regenerate `x.kif`; the generated header `#include`s `x_if.hpp`/`x_if.h`. Import cycles are an error. | Interfaces are shared across files without copying them. |
| `include <stdint.h>;` / `include "dev.h";` | Emits `#include` in the generated header (C and C++ outputs). | The 90% case of `header {}` with a one-liner. |
| `header { ... }` | Copied verbatim into the generated header, after the includes and before any declaration. For `typedef`s, `struct` forward declarations, macros the signatures use. | FreeBSD `.m` `HEADER`. Types are resolved by the C compiler, not parsed by kif. |
| `code { ... }` | Copied verbatim into the generated `.c` (FreeBSD backend). For `default` implementations. Ignored by the C++ backend (a `default <symbol>` is then expected to be visible through `header`/`include`). | FreeBSD `.m` `CODE`. |

### 3.2 `interface`

```
interface mmio cxx_only self device_t softc struct device_softc { ... }
```

An interface is a named set of methods. Clauses (all optional, each at most once, in any order):

| Clause | Meaning |
| --- | --- |
| `cxx_only` | The interface is C++-only: it may use `result<T>`, `span<T>`, `ref<X>`; the FreeBSD backend skips it (not an error). Without `cxx_only`, every method must be C-representable, else error KIF030. |
| `self <ctype>` | Type of the object argument of instance methods in the C backend (default `kobj_t`). `device_t` makes the wrapper `MMIO_READ(device_t dev, ...)`, matching newbus. The wrapper casts to `kobj_t` internally. |
| `errno positive\|negative` | How the `int` of every `cresult<>` method encodes errors in C (section 4.1). Default `positive` (FreeBSD). Without a `cresult<>` method the clause does nothing (warning KIFW003). |
| `version <N>` | Interface version, `N >= 1` (default 1). C++: `static constexpr unsigned version`; C: `#define <IF>_VERSION N`; listed in the manifest. A version other than 1 is part of every method's signature hash, so a version bump changes the signatures. It is metadata: kif does not negotiate versions. |
| `softc <ctype>` | Every implementer must begin with this type (C++: first base class; C: first member at offset 0). The generator emits `<IF>_SOFTC_CHECK(type, member)` (C) and a `static_assert` helper (C++). Methods may then take the typed head. Without it the interface says nothing about layout. |

The interface body is a list of methods; an empty interface is legal (a pure marker).

### 3.3 `method`

```
method read(off: u32, width: u8, out: ptr<u64>) -> int;
method write(off: u32, width: u8, value: u64) -> int default mmio_write_unsupported;
method reset() -> void default;
static method match(id: u32) -> int;
```

- **Instance method** (default): has an implicit first argument, the object (`self`), not written in the parameter list.
- **`static method`**: no object; dispatched through the class (FreeBSD `STATICMETHOD`). Its implementation has no
  `self` parameter. Same itable, one more slot.
- **Return type is mandatory** (`-> void` for none). Fallible C++-only methods return `result<T>`; plain C
  methods return `int`/`i32`/anything C, with whatever convention the C side uses. kif never maps integers to errors.
- **Parameters** are `name: type`, names unique within the method. At most 16 parameters (bounded so itable
  trampolines and C typedefs stay simple).
- **`default`**: the method has a default implementation used when a class does not provide one.
  - `default <symbol>`: `symbol` names a C function with the method's exact signature (including the `self`
    argument for instance methods). Mirrors FreeBSD `DEFAULT`.
  - bare `default`: the generator emits a no-op returning the zero value. Allowed only when the return type is
    `void`, an integer type, `bool`, or a pointer (zero value `0`/`false`/`NULL`); otherwise error KIF022.
  - A method **without** `default` that a class omits is a compile error when the class is built (no runtime
    "method not found").
- Adding a method is compatible only if it has `default`; changing parameters or return type changes the method's
  signature hash (section 5) and is caught at build time.

### 3.4 `foreign class`

```
foreign class sdhci_c {
  driver sdhci_generic_driver;     # C symbol: a driver_t / kobj_class_t defined by existing C code
  softc struct sdhci_slot;         # the C driver's softc type (first member of the child's softc)
  implements device, mmcbr;        # interfaces that C driver provides (must be C-visible interfaces)
}
```

Declares an existing C driver so a C++ class can derive from it. Nothing is generated for the C side.
For C++ the generator emits a constexpr constant named after the foreign class and static assertions:

| Member | Required | Meaning |
| --- | --- | --- |
| `driver <c_ident>;` | yes | The C object of type `driver_t`/`kobj_class_t`; the generated C++ takes its address and the C header must declare it (`include`/`header`). |
| `softc <ctype>;` | yes | The C softc type. The generator emits `static_assert(std::is_standard_layout_v<T>)`, and that the derived `Impl` begins with it at offset 0. |
| `implements a, b;` | no | Interfaces the C driver supplies. Only these (plus the derived class's own) can be named in `super<>` calls and `method<>` registrations. Each must be declared, not `cxx_only`. |

Rules: one `driver` and one `softc` per block; at most one foreign class per C++ class (a chain, not `DEFINE_CLASS_2`);
the block is C++-only output (the FreeBSD backend ignores it).

## 4. Types

| Type | Meaning in C | Meaning in C++ | Class |
| --- | --- | --- | --- |
| `void` | `void` | `void` | C |
| `bool` | `bool` (`<stdbool.h>`) | `bool` | C |
| `int` | `int` | `int` | C |
| `i8` `i16` `i32` `i64` | `int8_t` ... `int64_t` | same | C |
| `u8` `u16` `u32` `u64` | `uint8_t` ... `uint64_t` | same | C |
| `usize` / `isize` | `size_t` / `ssize_t` | `std::size_t` / `std::ptrdiff_t` | C |
| `cstr` | `const char *` | `const char *` | C |
| `ptr<T>` | `T *` | `T *` | C |
| `cptr<T>` | `const T *` | `const T *` | C |
| `fn(A, B) -> R` | `R (*)(A, B)` | `R (*)(A, B) noexcept` | C |
| C type (`struct foo`, `enum e`, `device_t`, `const struct x *`) | verbatim | verbatim | C (not verified by kif) |
| `span<T>` | not available | `reloco::span<T>` | C++-only |
| `result<T>` | not available | `reloco::result<T>` | C++-only |
| `ref<Name>` | not available | `handle<Name_if>` | C++-only |
| `str` | not available | `reloco::string_view` (borrowed pointer + length, not NUL-terminated) | C++-only |
| `cresult<void>` / `cresult<int>` / `cresult<i32>` | `int`, encoded per the `errno` clause | `reloco::result<void>` / `reloco::result<int>` | C, return type only |
| name of an `enum` or `struct` declared in a kif file | `typedef`ed integer / `struct` | `enum class` / `struct` | C |

Rules:

1. A method is **C-visible** iff all its types are of class C. A C-visible method inside a `cxx_only` interface is
   still emitted for C++ only.
2. A C++-only type in a method of a non-`cxx_only` interface is error KIF030 (never silently dropped or lowered).
3. `int`/`i32` have **no error semantics**; the generator never wraps them. Use `cresult<>` (C-visible) or
   `result<T>` (C++-only) when a method can fail.
4. C types are passed through textually and **not validated**; a typo is reported by the C compiler on the generated
   file. The generator only checks lexical shape (`ctype` production). Pointers in `ctype` use `*`, but prefer
   `ptr<T>`/`cptr<T>` for kif-known `T`.
5. `void` is valid only as a return type or inside `ptr<>`/`cptr<>` (a `void` parameter is KIF032).
   `ptr<void>`/`cptr<void>` are allowed. `ptr<span<..>>` and similar nesting of C++-only types inside `ptr` are
   error KIF031. `fn` parameters/return must be class C.
6. There are no arrays as types: use `ptr<T>` + `usize` (C) or `span<T>` (C++-only).
7. A signature has at most 16 parameters (KIF021).

### 4.1 `cresult<>` and the `errno` clause

`cresult<void>` and `cresult<int>` (or `cresult<i32>`) are the C-visible way to return a status. Plain `result<T>`
stays C++-only and has no C form. Only a method's return type can be a `cresult<>` (KIF035 elsewhere); `T` must be
`void`, `int` or `i32` (KIF033).

| | `errno positive` (default, FreeBSD) | `errno negative` (e.g. a kernel returning `-EINVAL`) |
| --- | --- | --- |
| failure | `+errno` | `-errno` |
| success / value | `0` and negative values (`DEVICE_PROBE` returns a negative priority) | `0` and positive values (a byte count) |
| `cresult<int>` value that does not fit | a positive value encodes as an `out_of_range` failure | a negative value encodes as an `out_of_range` failure |

C++ code always sees `reloco::result`. The conversion happens at the C boundary: `c_thunk` encodes the result a C++
method returned, `c_invoke` decodes the `int` a C method returned (docs/kobj-runtime.md). errno numbers are kernel
specific and the mapping between `reloco::error` and errno is lossy: by default reloco's `to_errno`/`from_errno` are
used; define `STRUCTO_KOBJ_ERRNO_MAP` to use your own (see `structo/kobj/status.hpp`). A bare `default` on a
`cresult<>` method returns success/0. For methods without a default, the generated C descriptor falls back to
`kobj_error_method` (`+ENXIO`), or under `errno negative` to a generated function returning `-ENXIO`. The C header
gets `<IF>_ERROR(e)`, `<IF>_FAILED(rc)` and `<IF>_ERRNO(rc)` helpers for the chosen style.

### 4.2 `enum` and `struct`

```
enum mode : u8 { off, idle = 5, run }    # run == 6; the underlying type defaults to i32
struct limits { low: i32; high: i32; }   # fields are C types (class C)
```

Declared types are used by name in method signatures (`method set(m: mode, l: cptr<limits>) -> int;`) and are shared
through `import`. An enum's underlying type must be an integer type (KIF060), every value must fit it (KIF061), and
enums and structs need at least one member (KIF062). Struct fields must be class C and cannot contain the struct itself
(KIF063). C++ gets `enum class mode : std::uint8_t` and a standard-layout `struct` whose fields are initialised to
zero; C gets `typedef uint8_t mode;` with `MODE_OFF`, `MODE_IDLE`, ... macros and `struct limits` plus a typedef. An
enum has a zero value for a bare `default`; a struct does not (KIF022).

## 5. Names and generated symbols

For file `mmio.kif` and `interface mmio { method read(...); static method match(...); }`:

| Output | Symbol |
| --- | --- |
| C++ header | `mmio_if.hpp`: `struct mmio_if` with tag types `mmio_if::read`, `mmio_if::match` (inside `namespace` if given) |
| C header/source | `mmio_if.h`, `mmio_if.c` |
| C method desc | `mmio_read_desc` (`struct kobjop_desc`), typedef `mmio_read_t`, wrapper `MMIO_READ(self, ...)` |
| C static method | wrapper `MMIO_MATCH(kobj_class_t cls, ...)` (calls `kobj_lookup_method`) |
| C softc check | `MMIO_SOFTC_CHECK(type, member)` (only with a `softc` clause) |
| Method id | `fnv1a64("mmio::read")` |
| Signature hash | `fnv1a64` of the canonical text `"mmio::read(u32,u8,ptr<u64>)->int;instance"` (`static` for static methods; type spelling normalised: single spaces, `ptr<T>` form, C types as written) |

Rules:

1. All generated link-visible symbols are `KIF_API` (default visibility; overridable macro): the C descriptors and
   the C++ default proxies. Both backends define it with `#ifndef KIF_API` in the header; define it before the include to
   override (e.g. `__declspec(dllexport)`). The C++ tag structs are header-only and need no export.
2. **Collision check**: two different (interface, method) pairs producing the same C symbol (`a_b` + `c` vs `a` + `b_c`)
   or the same id are error KIF040/KIF041. Interfaces defined in different files obey the same rule across the
   build (`--check-with` takes the other generated manifests; `add_kif_library` wires this).
3. Output is deterministic: same input, same bytes, no timestamps; the header carries the input path and a content
   hash as a comment. Edit the `.kif`, never the output.
4. Each C-visible default symbol is checked by a generated function-pointer assignment (C) / `static_assert`
   (C++), so signature mismatches are compile errors of the generated file, not silent miscalls.

## 6. Semantic rules (summary)

| # | Rule | Rationale |
| --- | --- | --- |
| 1 | Names unique per scope: interfaces per build, methods per interface, parameters per method, foreign classes per build. | Avoid ambiguous C symbols. |
| 2 | References resolve to earlier declarations (or imports). | One-pass generation, readable files. |
| 3 | Return type mandatory; `void` allowed. | Explicit signatures, stable hash. |
| 4 | Bare `default` needs a zero-valued return type. | No invented success value. |
| 5 | `cxx_only` interfaces are skipped, not rejected, by `--freebsd`. A C-visible interface must contain only C-class types. | Single source for both backends without silent loss. |
| 6 | `softc` type on an interface is inherited by a class implementing it. | Typed shared head without object-layout guessing. |
| 7 | A foreign class's `implements` interfaces must be C-visible. | The C driver cannot supply C++-only methods. |
| 8 | `import` cycles are errors; a file may be imported many times (idempotent). | Deterministic dependency order. |
| 9 | Unknown tokens, missing `;`, unbalanced braces are syntax errors with line:column. | Early, local failures. |

Opt-outs: there is no way to turn a check off. To use C++-only types in a method either put it in a `cxx_only`
interface or declare a second C-visible method; to use a type kif does not know, write it as a C type and provide it
through `header {}`/`include`.

## 7. Diagnostics

The generator prints `file:line:col: error KIFnnn: message` and exits non-zero; warnings are `KIFWnnn` and do not fail
(unless `--Werror`).

| Code | Condition |
| --- | --- |
| KIF001 | Syntax error (unexpected token / missing `;` or brace). |
| KIF002 | Unterminated verbatim block (no column-1 `}` line). |
| KIF003 | Invalid identifier (case, `__`, trailing `_`) or keyword used as name. |
| KIF004 | Invalid character / non-ASCII outside comments and verbatim blocks. |
| KIF010 | Duplicate interface / foreign class / method / parameter name. |
| KIF011 | Reference to an undeclared interface (`ref`, `implements`). |
| KIF012 | `import` file not found or import cycle. |
| KIF013 | Second `namespace` declaration. |
| KIF020 | Missing return type. |
| KIF021 | More than 16 parameters. |
| KIF022 | Bare `default` on a method whose return type has no zero value: a C++-only type, or a `struct`/`union` by value. |
| KIF023 | `default <symbol>` on an interface method with an invalid C identifier. |
| KIF030 | C++-only type in a method of a C-visible interface. |
| KIF031 | C++-only type nested inside `ptr`/`cptr`/`fn`. |
| KIF032 | Malformed C type. |
| KIF033 | `cresult<T>` with `T` other than `void`, `int`, `i32`. |
| KIF035 | `cresult<>` used anywhere but as a method return type. |
| KIF037 | Unknown `errno` style (use `positive` or `negative`). |
| KIF038 | Interface `version` below 1 (a non-integer is KIF001). |
| KIF060 | Enum underlying type is not an integer type. |
| KIF061 | Enumerator value does not fit the underlying type. |
| KIF062 | Empty enum or struct. |
| KIF063 | Struct field of a C++-only or `void` type, or a struct containing itself. |
| KIF040 | Generated C symbol collision. |
| KIF041 | Method id (fnv1a64) collision. |
| KIF050 | `foreign class` missing `driver` or `softc`, or a member given twice. |
| KIF051 | `foreign class` `implements` a `cxx_only` interface. |
| KIFW001 | Interface with no methods and no `softc` clause (marker only; informational). |
| KIFW002 | `code {}` block present but no C-visible interface (never emitted). |
| KIFW003 | `errno` clause on an interface that has no `cresult<>` method. |

## 8. Mapping to the backends

| Language element | `--cpp` (C++20) | `--freebsd` (C) |
| --- | --- | --- |
| `interface I` | `struct I_if` with a tag per method, itable layout, concepts | `I_if.h/.c` with `kobjop_desc`s |
| `method m` | tag `I_if::m` (id, signature hash, default); callable through `handle<I_if>` | `I_M(self, ...)` wrapper via `KOBJOPLOOKUP` ops cache |
| `static method` | tag with `static` flag | `I_M(kobj_class_t, ...)` |
| `default symbol` | itable fallback | `kobjop_desc.deflt` |
| bare `default` | generated no-op trampoline | generated `kobj_default_<I>_<m>` no-op in the `.c` |
| `cxx_only` | emitted | skipped |
| `self T` | ignored | wrapper argument type |
| `softc T` | base-class concept + `static_assert` | `I_SOFTC_CHECK` macro |
| `foreign class` | `foreign_class<&driver>` constant naming the C driver class | nothing |
| `enum` / `struct` | `enum class` / standard-layout `struct` | `typedef` + `NAME_ENUMERATOR` macros / `struct` + typedef |
| `cresult<T>` | `reloco::result<T>` plus `c_sig`/`errno_style` on the tag | `int` |
| `errno` | `errno_positive` / `errno_negative` in the tag | `<IF>_ERRNO_<STYLE>`, `<IF>_ERROR/FAILED/ERRNO` |
| `version N` | `version` constant | `<IF>_VERSION` |
| `header {}` / `include` | emitted in `_if.hpp` | emitted in `_if.h` |
| `code {}` | ignored | emitted in `_if.c` |
| `namespace` | wraps the output | ignored |

## 9. Complete example

```
# --- mmio.kif ---------------------------------------------------------------------------------
namespace structo::sim;                    # C++ output only: everything below lands in structo::sim
include <stdint.h>;                        # emitted as #include in the generated header

code {
/* A default implementation, written in C. 'obj' is the implicit self argument. */
static int mmio_write_unsupported(kobj_t obj, uint32_t off, uint8_t width, uint64_t value) { return -1; }
}

interface mmio {                           # becomes struct mmio_if (C++) and MMIO_* (C)
  method read(off: u32, width: u8, out: ptr<u64>) -> int;          # C-visible instance method
  method write(off: u32, width: u8, value: u64) -> int default mmio_write_unsupported;
  method reset() -> void default;                                   # generated no-op
  static method match(id: u32) -> int;                              # class-level (STATICMETHOD)
}

interface mmio_checked cxx_only {          # C++ only: skipped by --freebsd
  method read(off: u32, width: u8) -> result<u64>;
}

interface irq_sink {
  method raise(line: u32, level: bool) -> void;
}

import "device.kif";                       # declares interface 'device' (the C parent implements it)

foreign class sdhci_c {                    # existing C driver a C++ class derives from
  driver sdhci_generic_driver;
  softc struct sdhci_slot;
  implements device;
}
```

## 10. Reserved for later

Register-block descriptions, generics/templates over interfaces and an explicit language version statement are
intentionally absent from version 1. The identifiers `register`, `block` and `generic` are reserved for them (lexical
rule 6). (`version` is now the interface clause of section 3.2, not a file-level statement.)
