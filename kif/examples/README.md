# kif examples

The full guide with every use case is [`docs/kif-guide.md`](../../docs/kif-guide.md).

| Path | Contents |
| --- | --- |
| `kif/mmio_if.kif` | A `.kif` file with a `header {}` default, a bare `default`, a static method and a `cxx_only` interface |
| `m/led_if.m` | A small FreeBSD `.m` interface with `HEADER`, `CODE`, a `DEFAULT` and a `STATICMETHOD` |
| `run.sh` | Converts them to every output format; output goes to `out/` (git-ignored) |
| `classes/` | A plain C, FreeBSD-style driver implementing a kif interface (two classes, defaults, a static method) |
| `porting/` | Porting legacy C (a hand-written ops table) to a kif interface: `legacy/` before, `ported/` after |
| `cpp/` | Pure C++ examples on structo's `structo/kobj/kobj.hpp`: `sensors.cpp`, `bus.cpp` (handles, defaults, static methods) `c_interop.cpp` (C++ <-> C) and `status.cpp` (`cresult<>` with both `errno` styles, `enum`, `struct`, `str`, `version`) |
| `runtime/` | Stand-ins for FreeBSD's `sys/param.h` and `sys/bus.h` (`device_t`); `sys/kobj.h` is structo's drop-in in `include/structo/kobj/compat` |
| `demo.sh` | Builds and runs every program (C drivers, porting, C++ examples, allocators) |

```sh
./run.sh                    # convert every example
./run.sh kif/mmio_if.kif    # .kif -> out/mmio/{cpp,freebsd}
./run.sh m/led_if.m         # .m -> out/led/led_if.kif -> out/led/{cpp,freebsd}
./run.sh -o /tmp/gen FILE   # choose the output root

./demo.sh                   # build and run everything (needs cc and c++; CC/CXX override; RELOCO_INCLUDE sets reloco's include dir)
```

`run.sh` needs only `python3` (override with `PYTHON=...`). To syntax-check the generated C++ put `../tests/stubs` on
the include path. The C++ examples use the runtime in `include/structo/kobj/kobj.hpp` (see `docs/kobj-runtime.md`).

## classes: write a driver for a kif interface

1. Describe the device interface in `.kif` (`classes/mmio_if.kif`).
2. `kifc --freebsd gen mmio_if.kif` generates `mmio_if.h` (`MMIO_READ()` ... wrappers, `mmio_read_desc` ...) and
   `mmio_if.c` (descriptors and defaults).
3. A driver is ordinary C: a softc whose first member is the base `struct device`, one function per method, a
   `kobj_method_t` table using `KOBJMETHOD(<iface>_<method>, fn)` and `DEFINE_CLASS_0` (`classes/sim_uart.c`).
4. A class may implement only some methods. The rest come from the interface `default`; a method with no default
   returns `ENXIO` (`classes/sim_rom.c`).
5. Callers use only the generated wrappers (`classes/main.c`).

## porting: move legacy C to kif

The legacy code has a `struct led_ops` of function pointers, an `ops` pointer in the object, and dispatch helpers
with hand-written NULL checks. `porting/ported/` shows the change step by step (comments marked "AFTER, step N"):

| Legacy | kif |
| --- | --- |
| `struct led_ops` member | `method` in the interface (`ported/led_if.kif`) |
| member without an object argument | `static method` (receives the class) |
| `if (ops->member)` NULL check | `default` (a bare `default` is a no-op) |
| `ops` pointer in the object | `struct kobj` as the first member |
| `const struct led_ops x = {...}` | `kobj_method_t` table + `DEFINE_CLASS_0` |
| `LED_SET()` etc. helpers | generated wrappers with the same names, so call sites stay unchanged |

`porting/main.c` is shared by both versions and `demo.sh` checks that their output is identical.
