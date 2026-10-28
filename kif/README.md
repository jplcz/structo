# kif

The `.kif` ("kobj interface") language and its tooling.

| Path | Contents |
| --- | --- |
| `kif-editor/` | Syntax highlighting / editor support for `.kif` files (VS Code, JetBrains, Vim/Neovim, Sublime Text, Emacs, Tree-sitter) |
| `kiflang/` | Front end: lexer, recovering parser, semantic checker, ids/signature hashes, `python3 -m kiflang` command-line checker |
| `kiflsp/` | Language server (LSP over stdio) built on `kiflang` |
| `examples/` | Runnable samples for every use case (`demo.sh`, `run.sh`) |
| `tests/` | Python unittests for both, registered with ctest as `Kif.python_tests` |

Everything is standard-library Python 3; `kifc` generates C++ and FreeBSD C (see [`docs/kif-cmake.md`](../docs/kif-cmake.md)); `examples/` has runnable samples.

Start with the guide, [`docs/kif-guide.md`](../docs/kif-guide.md) (use cases and examples). The language itself is specified in [`docs/kif-language.md`](../docs/kif-language.md).
