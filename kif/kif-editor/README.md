# kif-editor

Editor support for `.kif` files (grammar: [`docs/kif-language.md`](../../docs/kif-language.md)).
`header { }` / `code { }` verbatim blocks are highlighted as embedded C; the C highlighting is deliberately
whatever the editor's stock C mode gives (crude is fine).

| Directory | Editor | Contents |
| --- | --- | --- |
| `samples/` | all | `example.kif`, a file that exercises every construct; open it to check highlighting |
| `vscode/` | VS Code, **JetBrains IDEs** | TextMate grammar, language configuration (comments, brackets, indentation), snippets |
| `vim/` | Vim, Neovim | `syntax/`, `ftdetect/`, `ftplugin/` |
| `sublime/` | Sublime Text | `kif.sublime-syntax`, comment preferences |
| `emacs/` | Emacs | `kif-mode.el` (font-lock, `#` comments, brace indentation) |
| `tree-sitter/` | Neovim, Helix, Zed | `grammar.js`, external scanner for verbatim blocks, `highlights.scm`, `injections.scm` |

## Install

**VS Code**: copy or symlink `vscode/` to `~/.vscode/extensions/jpelczar.kif-language-0.1.0` and reload, or run
`code --extensionDevelopmentPath=<path to>/kif/kif-editor/vscode`. Snippets: `interface`, `interfacecxx`,
`interfaceself`, `method`, `methoddefault`, `staticmethod`, `foreign`, `header`, `code`, `import`, `include`,
`namespace`.

**JetBrains IDEs** (CLion, IntelliJ, ...): *Settings > Editor > TextMate Bundles > +* and choose the `vscode/`
directory (a VS Code extension folder is a valid TextMate bundle).

**Vim / Neovim**: add the directory to the runtime path, e.g. `set rtp+=/path/to/kif/kif-editor/vim`, or copy
`vim/*` into `~/.vim` (Neovim: `~/.config/nvim`).

**Sublime Text**: copy the files of `sublime/` into `Packages/User/kif/`.

**Emacs**: `(add-to-list 'load-path "/path/to/kif/kif-editor/emacs") (require 'kif-mode)`; `.kif` files then open in
`kif-mode`. Indentation width: `kif-indent-offset` (default 2).

**Tree-sitter**: in `tree-sitter/` run `npx tree-sitter generate` (needs `tree-sitter-cli`) to produce `src/parser.c`
(not checked in), then register the directory as a parser in your editor (Neovim: `nvim-treesitter` custom parser
with `files = {"src/parser.c", "src/scanner.c"}` and copy `queries/` into `queries/kif/`; Helix/Zed: add it as a
language grammar). Check with `npx tree-sitter parse ../samples/example.kif`.

## Verification status

Tested: the TextMate grammar (tokenised the sample with `vscode-textmate`), the Vim syntax (headless, per-character
highlight groups), the Tree-sitter grammar (generated and parsed the sample with no errors; queries load).
Not tested: Sublime Text (YAML validity only), Emacs (not available here), and the editor integrations themselves
(extension loading, JetBrains import).

## Keeping in sync

The keyword and type lists appear in every grammar. When the language changes (`docs/kif-language.md`, section 1
rule 6 and section 4), update all of: `vscode/syntaxes/kif.tmLanguage.json`, `vim/syntax/kif.vim`,
`sublime/kif.sublime-syntax`, `emacs/kif-mode.el`, `tree-sitter/grammar.js` and `queries/highlights.scm`, and the
VS Code snippets.
