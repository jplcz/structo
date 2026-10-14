# kif guide

`kif` ("kobj interface") describes a set of methods once, in a `.kif` file, and generates everything needed to
implement and call them from **C++** (`structo/kobj/kobj.hpp`) and from **FreeBSD-style C** (`sys/kobj.h`,
makeobjops layout). Classes written in either language can be called from either language, and legacy FreeBSD
`.m` interfaces and hand-written C ops tables can be moved onto it.

| Document | Contents |
| --- | --- |
| this guide | Concepts, workflow, every use case with a runnable example |
| [`kif-language.md`](kif-language.md) | The language specification (grammar, rules, diagnostics `KIFnnn`) |
| [`kif-cmake.md`](kif-cmake.md) | `kifc` options and the CMake functions |
| [`kobj-runtime.md`](kobj-runtime.md) | The C++ runtime (`kobj.hpp`) and the drop-in C `<sys/kobj.h>` |
| [`../kif/kiflsp/README.md`](../kif/kiflsp/README.md), [`../kif/kif-editor/README.md`](../kif/kif-editor/README.md) | Language server and editor support |

## 1. Concepts

```
 .kif ──kifc──▶ <stem>_if.hpp/.cpp   C++ tags, handle<> calls, defaults      (needs structo/kobj/kobj.hpp)
      └──────▶ <stem>_if.h/.c        FreeBSD C: IFACE_METHOD() wrappers,      (needs sys/kobj.h)
                                      <iface>_<method>_desc descriptors, defaults
 .m  ──mimport──▶ .kif               FreeBSD interface files are imported once, then treated as .kif
```

| Term | Meaning |
| --- | --- |
| interface | A named set of methods (`interface mmio { ... }`) |
| method | `method read(off: u32) -> int;` An instance method receives the object first |
| `static method` | Class-level method: receives the class, not an object (`match()`-style probes) |
| `default` | What a class gets when it does not implement the method. A bare `default` is a generated no-op; `default fn` names your function; no default means a missing method fails (C: `ENXIO`, C++: compile error at bind time) |
| class | Implementation: in C a `kobj_method_t` table + `DEFINE_CLASS_0`; in C++ a `make_class<T>(method<Tag,&T::fn>...)` table |
| object | C: a struct whose first member is `struct kobj`. C++: any object of a class with a `klass` table; calls go through `handle<Iface>` |
| `self` type | C only: the type of the object argument in the generated wrappers (`self device_t`); see 5.1 |
| `cxx_only` | The interface uses C++ types (`result<T>`); the FreeBSD backend skips it; see 5.3 |
| `softc` | Layout contract: implementers begin with this type; see 5.2 |
| `foreign class` | Declares an existing C driver for a C++ class to extend; see 5.5 |

Rules of thumb: every interface method has a stable id and signature hash (see the manifest); a class may implement
any subset of methods when the rest have defaults; defaults, not NULL checks, are how optional behaviour is expressed.

## 2. Workflow

```sh
cd kif
python3 -m kiflang  -I include widget_if.kif                    # check only (syntax + semantics)
python3 -m kiflang.kifc --cpp gen/cpp --freebsd gen/bsd widget_if.kif   # generate (run from kif/ or set PYTHONPATH)
python3 -m kiflang.mimport legacy_if.m -o legacy_if.kif          # FreeBSD .m -> .kif (reports what it could not convert)
```

In a CMake project use `add_kif_library(... BACKENDS cpp freebsd)` (see [`kif-cmake.md`](kif-cmake.md)); in an
editor you get diagnostics, hover, rename, completion and formatting from the language server.

`kif/examples/run.sh` converts the samples to every format; `kif/examples/demo.sh` builds and runs every program
below (needs `cc` and `c++`; `RELOCO_INCLUDE` overrides the default `../reloco/include`; `-o DIR` chooses the
output directory). The test suite runs it (`Kif.python_tests`).

## 3. Use cases

All paths are under `kif/examples/`. The numbers are the directions in the matrix (the types are explained in section 4):

| # | From | To | Example |
| --- | --- | --- | --- |
| 3.1 | `.kif` | FreeBSD C class + C caller | `classes/` |
| 3.2 | `.kif` | C++ class + C++ caller | `cpp/sensors.cpp`, `cpp/bus.cpp` |
| 3.3 | legacy C ops table | `.kif` + kobj | `porting/` |
| 3.4 | FreeBSD `.m` | `.kif` → C++ and FreeBSD C | `m/led_if.m`, `run.sh` |
| 3.5 | C++ class | called from C (`IFACE_METHOD()`) | `cpp/c_interop.cpp` |
| 3.6 | C class | called from C++ through a typed tag | `cpp/c_interop.cpp` |
| 3.7 | any object | memory from reloco allocators or C callbacks | `cpp/allocators.cpp` |
| 3.8 | C++-only types | `span<T>`, `result<T>`, `ref<I>`, `cstr`, `fn` (section 4) | `cpp/dma.cpp` |

### 3.1 New FreeBSD-style C driver from `.kif`

```c
/* mmio_if.kif declares: interface mmio self device_t { method read(...); method write(...) default ...; ... }
 * `kifc --freebsd gen mmio_if.kif` writes gen/mmio_if.h (MMIO_READ(), MMIO_WRITE(), ...) and gen/mmio_if.c. */
#include <sys/kobj.h>
#include "mmio_if.h"

struct uart { struct device dev; /* first member: so wrappers can find the class */ char tx[64]; };

static int uart_read(device_t dev, uint32_t off, uint8_t width, uint64_t *out);   /* one function per method */
/* write/reset are not implemented: they come from the interface defaults */

static kobj_method_t uart_methods[] = {
    KOBJMETHOD(mmio_read, uart_read),        /* <iface>_<method> */
    KOBJMETHOD_END
};
DEFINE_CLASS_0(uart, uart_class, uart_methods, sizeof(struct uart));

device_t d = (device_t)kobj_create(&uart_class, M_KOBJ, M_WAITOK);   /* M_KOBJ is ignored (null) */
uint64_t v;
MMIO_READ(d, 0x04, 4, &v);                   /* dispatches through the class (cached lookup) */
kobj_delete((kobj_t)d, M_KOBJ);              /* unbinds and frees */
```

See `classes/sim_uart.c` (a UART with default `reset`), `classes/sim_rom.c` (read-only: `write` uses the default,
a method with no default returns `ENXIO`) and `classes/main.c` (callers use only the wrappers, including the static
`MMIO_MATCH(cls, id)`).

### 3.2 New C++ class from `.kif`

```cpp
// sensor_if.kif: interface sensor { method read(channel: u32, out: ptr<i32>) -> int;
//                                    method set_rate(hz: u32) -> int default rate_unsupported;
//                                    static method channels() -> u32; }
#include <structo/kobj/kobj.hpp>
#include "sensor_if.hpp"      // kifc --cpp gen sensor_if.kif
using namespace structo::kobj;

struct thermometer {
  int read(std::uint32_t ch, std::int32_t *out) noexcept;     // signature = the tag's `sig`
  static std::uint32_t channels() noexcept;                    // static method: no object
  inline static const auto klass = make_class<thermometer>(    // which function implements which tag
      method<demo::sensor_if::read, &thermometer::read>,
      method<demo::sensor_if::channels, &thermometer::channels>);   // set_rate: left to its default
};

thermometer t;
auto h = bind_handle<demo::sensor_if>(t);                      // non-owning; a temporary is rejected
int rc = h.call<demo::sensor_if::read>(0u, &v);                // arguments checked against the signature
auto n = bind_class<demo::sensor_if, thermometer>().call_static<demo::sensor_if::channels>();
```

A class with a missing method that has no default fails at `bind_handle` with a `static_assert`. `cpp/bus.cpp`
shows a memory-bus interface with several classes, defaults and static methods; `docs/kobj-runtime.md` lists every
compile-time check.

### 3.3 Port legacy C to kif

`porting/legacy/` has a hand-written `struct led_ops` of function pointers, an `ops` pointer in the object and NULL
checks in the call helpers. `porting/ported/` is the same program on kif; `porting/main.c` is shared and `demo.sh`
checks the outputs are identical. The steps (also marked "AFTER, step N" in the source):

| Legacy | kif |
| --- | --- |
| `struct led_ops` member | `method` in the interface (`ported/led_if.kif`) |
| member without an object argument | `static method` (receives the class) |
| `if (ops->member)` NULL check | `default` (a bare `default` is a no-op) |
| `ops` pointer in the object | `struct kobj` as the first member |
| `const struct led_ops x = {...}` | `kobj_method_t` table + `DEFINE_CLASS_0` |
| `LED_SET()` etc. helpers | generated wrappers with the same names, so call sites do not change |

The implementation functions stay as they are (a static method gains the class as its first argument).

### 3.4 Import a FreeBSD `.m` interface

```sh
python3 -m kiflang.mimport m/led_if.m -o out/led/led_if.kif   # then check and generate like any .kif
sh run.sh m/led_if.m                                          # does both and writes cpp/ and freebsd/
```

`mimport` converts `INTERFACE`, `METHOD`, `STATICMETHOD`, `DEFAULT`, `HEADER`/`CODE` and `# ` comments. Things it
cannot express (function-pointer parameters, `PROLOG`/`EPILOG`, invalid lines, keyword names that clash with kif
keywords, which it renames) are reported on stderr and left as comments, so nothing is silently dropped.

### 3.5 / 3.6 C++ and C calling each other

An interface generated with **both** backends (`cpp/counter_if.kif`: no C++-only types or defaults) has one C
descriptor per method and one C++ tag per method, so either side can be the implementer or the caller.

```cpp
// C++ class callable from C. Its object starts with `struct device`; the C table points at a thunk.
static kobj_method_t methods[] = {
    KOBJMETHOD(counter_read, (c_thunk<counter, demo::counter_if::read, &counter::read>())),
    KOBJMETHOD_END};
static struct kobj_class counter_class = {"counter", methods, sizeof(counter), nullptr, 0, nullptr};
counter c;
kobj_init(&c.dev.kobj, &counter_class);           // embedded object: kobj_init / kobj_uninit, never freed
COUNTER_READ((device_t)&c, 3, &v);               // C wrapper -> C++ member function

// C++ calling a method of a C class: look it up like C does, call it through the tag.
kobjop_t m = kobj_lookup_method(cls, nullptr, &counter_read_desc);
c_invoke<demo::counter_if::read>(m, obj, 5u, &out);   // argument types checked against the tag
```

### 3.7 Allocators

```cpp
// reloco allocator_ref (any allocator): the owner frees through the same allocator.
{ auto o = structo::kobj::create(cls, reloco::default_allocator()); }  // object_ptr (an owner)

// C callbacks: the allocator is remembered in the block and used to free it.
structo_allocator a = {c_alloc, c_free, /*ctx*/ nullptr};
kobj_t p = structo_kobj_create(&cls, &a);
structo_kobj_destroy(p);
```

`kobj_create(cls, M_KOBJ, M_WAITOK)` uses `reloco::default_allocator()`; `mtype` and `flags` are ignored for
source compatibility. The allocator and its context must outlive the objects it created.

## 4. Types: what, how, why

Types are the part of `.kif` that is least obvious, because the same `.kif` text becomes different C and C++
spellings. Full table: [`kif-language.md`](kif-language.md) section 4. The rule that ties everything together:

> A method is **C-visible** only if every type in it exists in C. A **C++-only** type (`span`, `result`, `ref`) in a
> normal interface is an error (KIF030), never silently dropped. Put such methods in a `cxx_only` interface.

The shared example is `cpp/dma_if.kif` + `cpp/dma.cpp`, run by `demo.sh`.

### 4.1 Types that exist in both languages

| Type | What it is | How to use it | Why it is like this |
| --- | --- | --- | --- |
| `int`, `u8`..`u64`, `i8`..`i64`, `usize`, `isize`, `bool` | Fixed-width integers (`uint32_t` in C and C++) | Write them as in the table; `usize` is `size_t` | Width is explicit so C and C++ agree on the signature hash and on the ABI |
| `ptr<T>` / `cptr<T>` | `T *` / `const T *` | Out-parameters: `out: ptr<u64>`; read-only input: `buf: cptr<u8>`. The callee must not keep the pointer after the call | `ptr<void>` and `cptr<void>` are allowed; prefer these to a textual `T *` because kif can check `T` |
| `cstr` | `const char *`, NUL-terminated, borrowed | Names and paths. Do not free it; copy it if you need it later | A named type for the most common pointer, easier to read than `cptr<i8>` |
| `fn(A, B) -> R` | A function pointer `R (*)(A, B)`; in C++ also `noexcept` | `on_done(cb: fn(u32) -> void)`. There is no context argument: carry state in the object or add a `ptr<void>` argument | C-compatible callbacks work from both languages; `noexcept` keeps exceptions out of C frames |
| C type (`struct foo`, `device_t`, `const struct x *`) | Pasted verbatim | Declare it in `header {}` or an `include`. It is **not verified** by kif: a typo is a C compiler error in the generated file | FreeBSD code already has these types; you do not have to model them in `.kif` |
| `int` return | **Plain value, no error meaning** | By convention drivers return 0 or an errno; kif never wraps it | Error handling is explicit: use `result<T>` when you want one |

`void` is valid only as a return type or inside `ptr<>`/`cptr<>`. There are no array types: use `ptr<T>` plus a
`usize` length in C, or `span<T>` in C++ (4.2). A signature has at most 16 parameters.

### 4.2 C++-only types: `span<T>`, `result<T>`, `ref<I>`

These exist only in `cxx_only` interfaces. The generated header includes `<reloco/span.hpp>` and
`<reloco/error.hpp>` for you, only when the file uses them.

**`span<T>`: a borrowed view of contiguous elements**

| | |
| --- | --- |
| What | `reloco::span<T>`: a pointer and a length. It does not own the memory |
| How | Caller: `dma.call<dma_if::fill>(reloco::span<std::uint8_t>(bytes, 8), 0xab)`. Callee: `dst.size()`, `dst.data()[i]` (reloco's span API) |
| Why | The `ptr<T>` plus `usize` pair of C cannot be mis-paired: pointer and length travel together, and reloco's span API gives the callee the size (`size()`) in the same object. Prefer it to `ptr<T>`/`usize` in C++-only code |
| Lifetime | The span is only valid during the call. Do not store it in the object, and do not pass a span to a temporary buffer that dies first |
| Not allowed | `ptr<span<T>>` (KIF031): C++-only types cannot hide inside `ptr`, `cptr` or `fn` |

**`result<T>`: a value or an error**

| | |
| --- | --- |
| What | `reloco::result<T>` = `reloco::expected<T, reloco::error>`. Either a `T` or a `reloco::error` such as `invalid_argument` |
| How | Callee: `return value;` or `return reloco::unexpected(reloco::error::invalid_argument);`. Caller: `auto r = h.call<dma_if::alloc>(256); if (r.has_value()) use(r.value());` (or reloco's `RELOCO_TRY`) |
| Why | `int` has no error meaning in kif, so a method that can fail with a useful value says so in its type. No exceptions and no magic negative numbers: the failure is part of the return type, so a caller has to look at it |
| Default | A bare `default` needs a zero value; `result<T>` has none (KIF022), so write `default my_fn` naming a function that returns an error |

**`ref<I>`: a handle to another object**

| | |
| --- | --- |
| What | A non-owning `structo::kobj::handle<I_if>` for **any** object whose class implements interface `I` (it must be declared in the same `.kif` or an import) |
| How | Caller: `dma.call<dma_if::attach>(bind_handle<buffer_if>(rb));`. Callee: `buf.call<buffer_if::size>()` |
| Why | It expresses "give me something that behaves like a buffer" without naming a concrete class, so the dependency is the interface. Implementations can be swapped (real, simulated, test double) and nothing needs a base class |
| Lifetime | The handle borrows the object. The object must outlive every use of the handle, and a callee that stores it must document that. A temporary cannot be bound |
| C | There is no C spelling. In C, pass the object as the interface's `self` type (for example `device_t`) |

### 4.2a Newer types at a glance

`cresult<>`, `str`, and `enum`/`struct` names are described in full (what, why, how, examples) in sections 5.8-5.11.

### 4.3 Mapping at a glance

| `.kif` | C (`--freebsd`) | C++ (`--cpp`) |
| --- | --- | --- |
| `read(off: u32, out: ptr<u64>) -> int` | `int MMIO_READ(device_t, uint32_t off, uint64_t *out)` | `int (std::uint32_t off, std::uint64_t *out)` |
| `name() -> cstr` | `const char *` | `const char *` |
| `on_done(cb: fn(u32) -> void)` | `void (*cb)(uint32_t)` | `void (*cb)(std::uint32_t) noexcept` |
| `fill(dst: span<u8>)` | not available (KIF030 unless `cxx_only`) | `reloco::span<std::uint8_t>` |
| `alloc(n: usize) -> result<u64>` | not available | `reloco::result<std::uint64_t>` |
| `attach(b: ref<buffer>)` | not available | `structo::kobj::handle<buffer_if>` |

### 4.4 Choosing a type

| You want to pass | Use | Instead of |
| --- | --- | --- |
| a result the callee fills in | `ptr<T>` out-parameter (both languages) | returning a struct by value |
| a buffer and its size, C++ only | `span<u8>` | `ptr<u8>` + `usize` |
| a buffer and its size, C too | `ptr<u8>` + `usize` | `span<u8>` (would make the method C++-only) |
| something that can fail with a reason | `result<T>` in a `cxx_only` interface, or `int` returning 0/errno in a shared one | a bare `int` with a hidden meaning |
| another object | `ref<I>` (C++), or the `self` type (C) | a raw `void *` |
| a callback | `fn(...)`, with state kept in the object | a C++ lambda or `std::function` (no C spelling) |

### 4.5 Example

```kif
// dma_if.kif: this is why the interface is cxx_only: it uses span, result and ref.
interface dma cxx_only {
  method fill(dst: span<u8>, value: u8) -> void;     // the caller's bytes, written in place
  method alloc(bytes: usize) -> result<u64>;         // an address or a reloco::error
  method attach(buf: ref<buffer>) -> int;            // any object that implements `buffer`
  method name() -> cstr;                             // borrowed, NUL-terminated
  method on_done(cb: fn(u32) -> void) -> int;        // noexcept function pointer, no context
}
```

```cpp
// dma.cpp: the class just spells the tag signatures.
void fill(reloco::span<std::uint8_t> dst, std::uint8_t value) noexcept;
reloco::result<std::uint64_t> alloc(std::size_t bytes) noexcept;     // returns a value or reloco::unexpected(error)
int attach(handle<demo::buffer_if> buf) noexcept;                    // call buf.call<demo::buffer_if::size>()
const char *name() const noexcept;
int on_done(void (*cb)(std::uint32_t) noexcept) noexcept;
```

Output of `demo.sh` for this example:

```
fill: bytes[0]=0xab bytes[7]=0xab
alloc(256): ok 0x1000
alloc(0): error
name: engine0
done callback: attached buffer size 16
```

## 5. Language elements: what, why, how

The elements below are not obvious from the syntax alone. Each says what it is, why it exists and how to use it.

### 5.1 `self <ctype>`

**What:** the C type of the object argument in the generated C wrappers (default `kobj_t`). C only; C++ ignores it.

**Why:** FreeBSD code passes `device_t`, not `kobj_t`. With `self device_t` the wrapper keeps the call sites of
existing drivers unchanged (`MMIO_READ(dev, ...)`), and the wrapper casts to `kobj_t` internally.

```
# Without self:  int MMIO_READ(kobj_t obj, uint32_t off);   (callers must cast)
# With self:     int MMIO_READ(device_t dev, uint32_t off); (same call sites as the newbus original)
interface mmio self device_t { method read(off: u32) -> int; }
```

Use it when porting code whose objects have their own handle type. Skip it for new code that uses `kobj_t`.

### 5.2 `softc <ctype>` on an interface

**What:** a layout contract: every class implementing the interface must start with this type (C++: first base
class; C: first member, offset 0).

**Why:** several interfaces, and generic code such as a bus, then share one typed head (for example
`struct device_softc { device_t dev; }`) without guessing the object layout. The generator turns a violation into a
build error rather than memory corruption.

```
interface mmio softc struct device_softc { method read(off: u32) -> int; }
```

```c
struct uart_softc { struct device_softc head; /* must be first */ int baud; };
MMIO_SOFTC_CHECK(struct uart_softc, head);   /* static assert: head is at offset 0 and has the right type */
```

C++: derive from `device_softc` first (`struct Uart : device_softc, ...`); the generated `softc_type` alias and
`static_assert` helper check it.
Use it when implementers must share a common header. Skip it when objects are opaque.

### 5.3 `cxx_only`

**What:** marks an interface as C++-only. It may use `span<T>`, `result<T>`, `ref<I>` (section 4.2).

**Why:** C has no spelling for those types, and kif never silently drops a method. Without `cxx_only`, a
C++-only type is the error KIF030. With it, the FreeBSD backend skips the interface and a C driver cannot
implement it (a foreign class cannot list it either, KIF051).

```
interface mmio { method fill(dst: span<u8>) -> void; }        # error KIF030: span has no C spelling
interface dma cxx_only { method fill(dst: span<u8>) -> void; } # fine: no C wrapper is generated
```

Rule of thumb: put the part both languages must share in a normal interface and the C++ extras in a
separate `cxx_only` interface of the same class.

### 5.4 `static method`

**What:** a class-level method: it receives the class, not an object.

**Why:** probes such as `match()`/`probe()` run before any object exists. In C++ the call is made through
`class_handle`, in C through the class's method table.

```
interface device { static method probe() -> int;   method attach() -> int; }
```

### 5.5 `foreign class`

**What:** a declaration of an **existing C driver** (a `kobj_class_t`/`driver_t` you do not want to rewrite) so
that a C++ class can extend it. Nothing is generated for the C side.

**Why:** large C drivers (for example `sdhci`) are not rewritten when you want to change one method in C++.
The foreign class names the C driver and its softc so the C++ class can reuse the rest, and so that the layout
rule (the C softc comes first) is checked at compile time.

```
include "sdhci.h";
foreign class sdhci_c {
  driver sdhci_generic_driver;  # the C kobj_class_t symbol that C code defines; its address is taken
  softc struct sdhci_slot;      # the C driver's softc; the C++ class's object must start with it (static_assert)
  implements device, mmcbr;     # interfaces the C driver already provides; only these are visible to super<> calls
}
```

How it works today: kifc emits a constant `sdhci_c` (`foreign_class<&::sdhci_generic_driver>{}`) and
`static_assert(std::is_standard_layout_v<struct sdhci_slot>)`. The `implements` list is checked: every name must be
declared, C-visible (not `cxx_only`). Use it when you extend a C driver from C++ and skip it for new classes.
The C++ runtime's `foreign_class<&driver>` is minimal: `foreign_class<&d>{}.driver()` returns a reference to the C
driver class, to be used with the generated C descriptors and `c_invoke<Tag>(...)`. There is no `super<>` yet.

### 5.6 `include`, `header { }`, `code { }`, `import`, `namespace`

| Element | What | Why / when |
| --- | --- | --- |
| `include <x.h>;` | `#include` in the generated header | The types your signatures use (`device_t`). |
| `header { ... }` | C text copied into the generated header | Typedefs, forward declarations and macros the signatures need; kif does not parse it. |
| `code { ... }` | C text copied into the generated `.c` / `.cpp` | The bodies of `default` functions; they are visible only in the generated source. Warning KIFW002 if there is no C-visible interface to put it into. |
| `import "x.kif";` | Use interfaces from another file | Share an interface without regenerating it; the generated header includes `x_if.hpp`/`x_if.h`. |
| `namespace demo;` | C++ namespace of the generated code | Avoids clashes; C names are never namespaced. |

### 5.7 `default`

A bare `default` is a generated no-op for methods returning `void` or an integer. A method returning `result`,
`span` or `ref` needs a named function (`default fn_name;`), else KIF022, because there is no sensible no-op
value. Default functions must be `noexcept` in C++. Without any default a missing method fails with `ENXIO` (C) or
a compile error when bound (C++).

### 5.8 `cresult<void>` / `cresult<int>` and `errno positive|negative`

**What:** `cresult<>` is a method **return type** meaning "success or an error, visible from both C and C++".
In C++ it is `reloco::result<void>` / `reloco::result<int>`. In C it is a plain `int`. The interface clause
`errno positive` or `errno negative` says how that `int` encodes an error. Plain `result<T>` has no C form.

**Why:** C drivers return an `int`, and C++ code wants `reloco::result`. Without kif, each call site converts by hand
and gets the sign wrong. Kernels disagree about the sign: FreeBSD returns `+EINVAL`, while some kernels return
`-EINVAL` and use positive numbers as results (a byte count). The error sign is a property of the interface, so it is
declared once there. Only the sign of an error is reserved. The other side, including 0, is always a value, so a
FreeBSD `DEVICE_PROBE` can return a negative priority and `read` can return a positive count.

| Style | Failure | Value / success |
| --- | --- | --- |
| `errno positive` (default) | `rc > 0` is `+errno` | `rc <= 0` (probe priorities are negative) |
| `errno negative` | `rc < 0` is `-errno` | `rc >= 0` (counts) |

**How:**

```
interface probe_dev errno positive version 2 {   # FreeBSD style; `errno positive` is also the default
  method probe() -> cresult<int>;                # C: int (0 or negative = priority, positive = errno)
  method attach() -> cresult<void>;              # C: int (<= 0 = success, positive = errno)
}
interface rx_dev errno negative {                # a kernel that returns -errno
  method read(max: u32) -> cresult<int>;         # C: int (>= 0 = bytes read, negative = -errno)
}
```

```cpp
// C++ implementation: always reloco::result. kif converts at the C boundary, per interface.
reloco::result<int> probe() noexcept { return -20; }          // valid value under `errno positive`
reloco::result<void> attach() noexcept {
  return reloco::unexpected(reloco::error::invalid_argument); // C sees +EINVAL (or -EINVAL under `errno negative`)
}
// A C++ caller through a handle gets reloco::result back, even if the implementation is a C driver:
auto r = probe_handle.call<demo::probe_dev_if::probe>();      // decoded from the C int
```

```c
/* C caller, FreeBSD style. The generated header adds helpers for the chosen style:
   <IF>_FAILED(rc) is true when rc is an error, <IF>_ERRNO(rc) is the positive errno,
   <IF>_ERROR(e) builds the return value for the errno e. */
int rc = PROBE_DEV_PROBE(dev);
if (PROBE_DEV_FAILED(rc)) return PROBE_DEV_ERRNO(rc);
return PROBE_DEV_ERROR(EINVAL);   /* +EINVAL here, -EINVAL under errno negative */
```

Notes:
- Errno numbers differ per kernel and the reloco-error <-> errno mapping is lossy (best approximation). The default
  uses reloco's `to_errno`/`from_errno`. To use your kernel's numbers define `STRUCTO_KOBJ_ERRNO_MAP` before
  including `structo/kobj/kobj.hpp`, as a type with static `to_errno(reloco::error)` and `from_errno(int)`, both
  working on positive errno values.
- A bare `default` on a `cresult<>` method returns success (0). With no default, a missing C method fails with
  `+ENXIO` (`-ENXIO` under `errno negative`).
- A `cresult<int>` value of the wrong sign (for example a negative count under `errno negative`) cannot be encoded and
  becomes an `out_of_range` failure.
- Errors: `cresult` outside a return type is KIF035, `cresult<u64>` is KIF033, an unknown style is KIF037, an `errno`
  clause with no `cresult<>` method is warning KIFW003. Runnable: `cpp/status_if.kif` + `cpp/status.cpp`.

### 5.9 `enum` and `struct`

**What:** type declarations inside a `.kif` file. An `enum` is a set of named integer constants with an underlying
integer type (default `i32`). A `struct` is a record of C-typed fields.

**Why:** a method that takes a mode or a limits record needs the same type in C and C++. Without kif you write a C
header, a C++ mirror and hope they agree. Declared once, the generator emits both and keeps the layout identical
(C++ checks `std::is_standard_layout`). Use them for small plain data crossing the interface, not for rich types.

**How:**

```
# Underlying type u8; `run` is 6 because an enumerator without `=` is the previous one + 1.
enum mode : u8 { off, idle = 5, run }
# Fields are C types, shared across the interface; no nested kif structs by value of itself (KIF063).
struct limits { low: i32; high: i32; }

interface probe_dev {
  method attach(m: mode, l: cptr<limits>) -> cresult<void>;   # use them by name, also through import
}
```

```cpp
// C++: enum class mode : std::uint8_t { off = 0, idle = 5, run = 6 };  struct limits { std::int32_t low = {}; ... };
demo::limits lim{0, 10};
chip.attach(demo::mode::run, &lim);
```

```c
/* C: typedef uint8_t mode; #define MODE_OFF ((mode)0) ... #define MODE_RUN ((mode)6); struct limits {...}; */
struct limits lim = { 0, 10 };
PROBE_DEV_ATTACH(dev, MODE_RUN, &lim);
```

Notes: the underlying type must be an integer (KIF060), values must fit it (KIF061), an empty enum or struct is
KIF062. A bare `default` on a method returning an enum gives the zero value; a struct by value has none (KIF022).
For existing C types keep using plain C type names in `header {}`; declare in kif only types you want generated.

### 5.10 `str`

**What:** a C++-only type, `reloco::string_view`: a borrowed pointer and a length, not NUL-terminated.

**Why:** `cstr` (`const char *`) loses the length and forces `strlen`; `str` carries it and fits reloco's safe string
API. It is C++-only because C has no such type, so a method using it needs a `cxx_only` interface (otherwise
KIF030). Use `cstr` when C must see the method.

**How:**

```
interface describe cxx_only {
  method label() -> str;              # returns a view; the owner keeps the text alive
  method set_label(s: str) -> void;   # the callee must copy if it keeps the text after returning
}
```

```cpp
reloco::string_view label() noexcept { return label_; }   // view of a member: valid while the object lives
d.call<demo::describe_if::set_label>(reloco::string_view("chip0"));   // a literal outlives everything
```

A `str` result borrows from the object, so do not use it after the object is destroyed or changed.

### 5.11 `version N`

**What:** an interface clause giving a number, `N >= 1` (default 1). **Why:** to tell a changed interface apart from
the old one in manifests and signature hashes when it is released to code you do not rebuild together. **How:**

```
interface probe_dev version 2 { ... }
```

C++ gets `probe_dev_if::version` (`static constexpr unsigned`), C gets `#define PROBE_DEV_VERSION 2`, and the
manifest (`--manifest`) lists it. A version other than 1 is mixed into every method's signature hash, so a
version bump makes old and new implementers mismatch at the signature check instead of at run time. kif does not
negotiate versions: you compare `version` yourself where it matters. `version < 1` is KIF038.

### 5.12 `foreign_class` in the C++ runtime

**What:** `structo::kobj::foreign_class<&c_driver>` is a C++ constant for an existing C `kobj_class_t`; `driver()`
returns a reference to it. kifc emits it for every `foreign class` block (section 5.5).

**Why:** to call methods a C driver implements, without rewriting it. **How:**

```cpp
// sdhci_generic_driver is the C class symbol named in `driver ...;`. Look the method up as C would, then call it
// through the tag so the arguments and the result type are checked (cresult<> is decoded for you).
constexpr auto fc = foreign_class<&sdhci_generic_driver>{};
kobjop_t m = kobj_lookup_method(&fc.driver(), nullptr, &mmcbr_get_ro_desc);   // descriptor from the generated C header
auto r = c_invoke<demo::mmcbr_if::get_ro>(m, obj);
```

Limits: no `super<>` (calling the C method from a C++ override) and no automatic descriptor access yet; you pass
the descriptor from the C header yourself.

## 6. Choosing a path

| You have | Use |
| --- | --- |
| New code, C++ only | 3.2; add `cxx_only` interfaces if you want `result<T>` and similar |
| New code, may be called from C | an interface without C++-only types, both backends (3.5) |
| A FreeBSD driver or `.m` file | 3.4, then keep the C driver as is; implement new classes in either language |
| Hand-written C function-pointer tables | 3.3 |
| Hardware simulator blocks | one `.kif` per bus/register interface; simulated and real drivers implement the same interface |

## 7. Threads and memory

- Class compilation and descriptor-id assignment are serialised by one lock; method lookup is lock-free: the
  per-class cache slots are single pointers to immutable method entries, read and written with relaxed atomics.
- The cache is the usual FreeBSD 256-entry direct-mapped table; a collision only costs a table scan.
- `compile()` allocates the method table outside the lock (so an allocator that takes its own locks cannot deadlock
  against it) and publishes it under the lock; a racing compiler frees its duplicate.
- Do not free a class (`kobj_class_free`) while other threads create objects of it.
- Handles (`handle<>`, `class_handle<>`) never own their object. A default-constructed handle traps on call.

## 8. Not in version 1

Register-block descriptions, generics over interfaces and a file-level language version statement are
intentionally absent; the identifiers `register`, `block` and `generic` are reserved for them
([`kif-language.md`](kif-language.md) section 10). There is no newbus integration or `super<>` for `foreign_class`.
