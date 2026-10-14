# kif examples

| Path | Contents |
| --- | --- |
| `kif/mmio_if.kif` | A `.kif` file with a `header {}` default, a bare `default`, a static method and a `cxx_only` interface |
| `m/led_if.m` | A small FreeBSD `.m` interface with `HEADER`, `CODE`, a `DEFAULT` and a `STATICMETHOD` |
| `run.sh` | Converts them; output goes to `out/` (git-ignored) |

```sh
./run.sh                    # every example
./run.sh kif/mmio_if.kif    # .kif -> out/mmio/{cpp,freebsd}
./run.sh m/led_if.m         # .m -> out/led/led_if.kif -> out/led/{cpp,freebsd}
./run.sh -o /tmp/gen FILE   # choose the output root
```

Needs only `python3` (override with `PYTHON=...`). To compile the output, put `../tests/stubs` on the include path.
