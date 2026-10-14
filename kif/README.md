# kif

The `.kif` ("kobj interface") language and its tooling.

| Path | Contents |
| --- | --- |
| `kif-editor/` | Syntax highlighting / editor support for `.kif` files (VS Code, JetBrains, Vim/Neovim, Sublime Text, Emacs, Tree-sitter) |
| `kiflang/` | Front end: lexer, recovering parser, semantic checker, ids/signature hashes, `python3 -m kiflang` command-line checker |
| `kiflsp/` | Language server (LSP over stdio) built on `kiflang` |
| `tests/` | Python unittests for both, registered with ctest as `Kif.python_tests` |

Everything is standard-library Python 3; nothing here generates code yet (this phase is IDE tooling only).

The language itself is specified in [`docs/kif-language.md`](../docs/kif-language.md).
