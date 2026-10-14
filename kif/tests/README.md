# tests

Python `unittest` suites for `kiflang` and `kiflsp` (standard library only).

| File | Covers |
| --- | --- |
| `test_kiflang.py` | One case per diagnostic code, parser recovery, imports, fnv1a64 vectors, signature text, the `kif-editor/samples/example.kif` file checks clean |
| `test_kiflsp.py` | Server requests, `didChange` re-diagnosis, cross-file definition, formatting, stdio framing and a real subprocess session |

Run: `cd kif && python3 -m unittest discover -s tests -v`. With CMake they are the ctest test `Kif.python_tests`
(`ctest --test-dir build -R Kif`).
