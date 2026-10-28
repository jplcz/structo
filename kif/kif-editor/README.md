# kif-editor

Editor support for `.kif` files (grammar: [`docs/kif-language.md`](../../docs/kif-language.md)).
`header { }` / `code { }` verbatim blocks are highlighted as embedded C; the C highlighting is deliberately
whatever the editor's stock C mode gives (crude is fine).

| Directory | Editor | Contents |
| --- | --- | --- |
| `samples/` | all | `example.kif`, a file that exercises every construct; open it to check highlighting |
| `vscode/` | VS Code, **JetBrains IDEs** | TextMate grammar, language configuration, snippets, and `extension.js`, the language-server client (VS Code only) |
| `vim/` | Vim, Neovim | `syntax/`, `ftdetect/`, `ftplugin/` |
| `sublime/` | Sublime Text | `kif.sublime-syntax`, comment preferences |
| `emacs/` | Emacs | `kif-mode.el` (font-lock, `#` comments, brace indentation) |
| `tree-sitter/` | Neovim, Helix, Zed | `grammar.js`, external scanner for verbatim blocks, `highlights.scm`, `injections.scm` |

## Install

**VS Code**: build and install the packaged extension (it bundles the language server):

```
cd kif/kif-editor/vscode
npm ci --omit=dev
mkdir -p server && cp -r ../../kiflang ../../kiflsp server/
npx @vscode/vsce package --out /tmp/kif-language.vsix
code --install-extension /tmp/kif-language.vsix --force      # add --profile <name> for a non-default profile
```

Then run *Developer: Reload Window* (restart VS Code if the extension is not listed). Or install a released
`.vsix` via *Extensions > ... > Install from VSIX*. Notes:

- Extensions are installed per profile. If the workspace uses a non-default profile, install with
  `--profile <name>` (check *Settings Profile* in the gear menu), otherwise the extension is not visible there.
- Do not symlink the folder into `~/.vscode/extensions`: VS Code did not pick it up, and its stale entry blocked
  later installs ("Please restart VS Code before reinstalling").
- To develop the extension itself, run `code --extensionDevelopmentPath=<path to>/kif/kif-editor/vscode`
  (the extension then finds the server in the checkout).
- Keyword lists in every highlighter come from `kiflang/ast.py` (`KEYWORD_GROUPS`). After changing them run
  `python3 kif/kif-editor/gen_syntax.py` (rewrites the vim, emacs, vscode, sublime and tree-sitter lists);
  `--check` fails if any is stale (a unit test runs it). `positive`/`negative` are contextual and only highlighted
  by tree-sitter.
- Snippets: `interface`, `interfacecxx`, `interfaceself`, `method`, `methoddefault`, `staticmethod`, `foreign`, `enum`, `struct`, `errno`,
  `header`, `code`, `import`, `include`, `namespace`.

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

## Language server (diagnostics, hover, navigation, rename, formatting)

The server is [`../kiflsp`](../kiflsp/README.md) (Python 3, standard library only, no install step). The VS Code
extension starts it itself (setting `kif.server.python`, default `python3`; `kif.server.includeDirs` adds import
search directories; `kif.server.enabled` turns it off). The packaged `.vsix` carries a copy of the server in
`server/`; with `--extensionDevelopmentPath` it uses the one in the checkout.

Other LSP clients: run `python3 /path/to/kif/kiflsp` over stdio, file type `kif`, and pass
`initializationOptions = { includeDirs = {...} }` if you need import directories.

```lua
-- Neovim (0.11+): .kif files need filetype 'kif' (the vim/ directory above provides it)
vim.lsp.config("kif", { cmd = { "python3", "/path/to/kif/kiflsp" }, filetypes = { "kif" }, root_markers = { ".git" } })
vim.lsp.enable("kif")
```

```elisp
;; Emacs (eglot)
(add-to-list 'eglot-server-programs '(kif-mode . ("python3" "/path/to/kif/kiflsp")))
```

Helix (`languages.toml`): `[language-server.kif]` with `command = "python3"`, `args = ["/path/to/kif/kiflsp"]`, then
`[[language]] name = "kif"`, `file-types = ["kif"]`, `language-servers = ["kif"]`, `comment-token = "#"`.
JetBrains: install the LSP4IJ plugin and add a user-defined server with the same command and the `*.kif` pattern.
Sublime Text: the LSP package with a client entry using the same command and selector `source.kif`.

## FreeBSD `.m` preview and conversion

With the extension installed, open a FreeBSD `*_if.m` file:

- Editor title button / context menu **kif: Preview as .kif (from FreeBSD .m)** opens a read-only, live-updating
  `.kif` view beside the `.m` file.
- Context menu / explorer **kif: Convert FreeBSD .m to .kif file** writes `<name>.kif` and `<name>_if.cpp` (the `code {}` bodies and default proxies) next to the `.m` file.

Both use the language server request `kif/importM`; rules are in `../kiflang/README.md`.

## C++ preview

**kif: Preview generated C++ (header and source)** (editor title button, context menu) works on `.kif` and on `.m` files (the
`.m` is converted first). It opens one live, read-only window beside the source holding `<name>_if.hpp` followed by `<name>_if.cpp` (separated by a rule), rendered by
`kiflang.cxxpreview` through the request `kif/cxxPreview`. It is a preview of the layout in
`docs/kif-language.md` section 5 (method tags, slots, signatures, defaults, foreign classes), not the code
generator; the generator's final output may differ in detail. Source errors are flagged in the first line.
The `.cpp` part is described in `../kiflang/README.md`.

## Verification status

Tested: the TextMate grammar (tokenised the sample with `vscode-textmate`), the Vim syntax (headless, per-character
highlight groups), the Tree-sitter grammar (generated and parsed the sample with no errors; queries load).
The language server is tested by `kif/tests` (see [`../tests`](../tests/README.md)), not yet against a real editor.
Not tested: Sublime Text (YAML validity only), Emacs (not available here), and the editor integrations themselves
(extension loading, JetBrains import).

## Keeping in sync

The keyword and type lists appear in every grammar. When the language changes (`docs/kif-language.md`, section 1
rule 6 and section 4), update all of: `vscode/syntaxes/kif.tmLanguage.json`, `vim/syntax/kif.vim`,
`sublime/kif.sublime-syntax`, `emacs/kif-mode.el`, `tree-sitter/grammar.js` and `queries/highlights.scm`, and the
VS Code snippets.
