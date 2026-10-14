# kiflang

Front end for `.kif` files. The normative language definition is [`docs/kif-language.md`](../../docs/kif-language.md);
this package implements it and nothing else (no code generation, no FreeBSD `.m` input).

| Module | Contents |
| --- | --- |
| `source.py` | `Pos`/`Range` (0-based line and column, same as LSP) |
| `lexer.py` | `lex(text)`: tokens plus lexical diagnostics; never raises |
| `ast.py` | Syntax tree; every node carries source ranges |
| `parser.py` | `parse(text)`: recovering parser, `valid_name()` |
| `checker.py` | `analyze(key, text, resolver)`: parse + semantic rules, imports through a resolver |
| `ids.py` | `fnv1a64`, `method_id`, `signature_text`, `signature_hash` |
| `diagnostics.py` | `Diagnostic` (range, severity, code, message) |

## Use

```python
from kiflang import analyze

def resolver(importing_key, path):
    # Return (key, text) for an import, or None when it does not exist. The key identifies the file
    # (a path or URI); it is what cycle detection and Module.key use.
    return None

mod = analyze("mmio.kif", open("mmio.kif").read(), resolver)
for d in mod.diagnostics:               # Diagnostic(range, severity, code, message)
    print(d.format("mmio.kif"))         # mmio.kif:3:9: error KIF020: missing return type ...
iface = mod.interfaces["mmio"].node     # Interface AST (also holds imported ones, see Symbol.module)
```

Command line: `python3 -m kiflang [--Werror] [-I importdir]... file.kif...` prints `file:line:col: error KIFnnn: ...`
and exits 1 when there is an error (or a warning with `--Werror`).

The parser recovers at the next `;` / `}` / item keyword, so a half-typed file still produces a tree for outlines
and navigation. Imports are resolved relative to the importing file, then the `-I` directories; the names of
transitively imported files are visible.

## Diagnostics

There is no way to switch a check off (spec section 6); the "Fix" column is how to get rid of it.

| Code | Rule | Rationale | Fix | Example |
| --- | --- | --- | --- | --- |
| KIF001 | Syntax error | Early, local failures | Fix the token the message names | `method m( -> void;` |
| KIF002 | Verbatim block with no column-1 `}` line | Verbatim C may contain braces, so only a lone `}` in column 1 closes it | Add the closing line | `header {` ... end of file |
| KIF003 | Name must match `[a-z][a-z0-9_]*`, no `__`, no trailing `_`, not a keyword | Names become C symbols and `<IF>_<METHOD>` macros | Rename | `method Read()` |
| KIF004 | Invalid character outside comments/verbatim | Keeps the language ASCII | Remove it | `interface a { @ }` |
| KIF010 | Duplicate interface, foreign class, method or parameter | Ambiguous symbols | Rename one | two `method m` |
| KIF011 | Reference to an undeclared interface (`ref<>`, `implements`) | One-pass generation | Declare or import it first | `implements nope;` |
| KIF012 | Import not found or cyclic | Deterministic dependency order | Fix the path or break the cycle | `import "x.kif";` |
| KIF013 | Second `namespace` | One C++ namespace per file | Remove one | |
| KIF020 | Missing return type | Explicit signatures, stable hash | Add `-> void` | `method m();` |
| KIF021 | More than 16 parameters | Bounded itable trampolines | Group into a struct | |
| KIF022 | Bare `default` on a type with no zero value (C++-only type, `struct`/`union` by value) | No invented success value | Name a function: `default sym` | `-> struct s default;` |
| KIF023 | `default` followed by something that is not a C identifier | | Use `default sym;` | `default "x";` |
| KIF030 | C++-only type (`span`, `result`, `ref`) in a C-visible interface | Never silently dropped | Mark the interface `cxx_only` | `-> result<u8>` |
| KIF031 | C++-only type nested in `ptr`/`cptr`/`fn` | C cannot express it | Pass it by value in a `cxx_only` interface | `ptr<span<u8>>` |
| KIF032 | Malformed C type, or `void` as a parameter | kif checks only the lexical shape | Fix the type; use `ptr<void>` | `x: const`, `x: void` |
| KIF040 | Two methods produce the same C symbol `<iface>_<method>` | Link-time clash | Rename | `a_b::c` vs `a::b_c` |
| KIF041 | Two methods have the same fnv1a64 id | Dispatch would be ambiguous | Rename | |
| KIF050 | `foreign class` lacks `driver` or `softc`, or repeats one | The C++ side needs both | Add or remove | |
| KIF051 | `foreign class` implements a `cxx_only` interface | A C driver cannot supply it | Remove it from `implements` | |
| KIFW001 | Empty interface without `softc` (warning) | Probably unfinished | Add methods or a `softc` clause | `interface a { }` |
| KIFW002 | `code {}` but no C-visible interface (warning) | The block is never emitted | Remove it or add a C-visible interface | |

Method ids and signature hashes (`ids.py`) follow spec section 5: id = `fnv1a64("iface::method")`; signature =
`fnv1a64("iface::method(u32,u8,ptr<u64>)->int;instance")`.
