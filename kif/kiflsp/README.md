# kiflsp

Language server for `.kif` (Language Server Protocol, JSON-RPC over stdio). Python 3, standard library only; it
is built on [`kiflang`](../kiflang/README.md), so it reports exactly the diagnostics the checker defines.

```
python3 /path/to/kif/kiflsp        # speaks LSP on stdin/stdout; works from any directory
```

How to connect it to each editor: [`kif-editor/README.md`](../kif-editor/README.md).

## Features

| LSP request | Behaviour |
| --- | --- |
| `publishDiagnostics` | Every open document is re-analysed on each edit (full sync); errors and warnings with `KIFnnn` codes |
| `documentSymbol` | Namespace, interfaces with their methods, foreign classes |
| `definition` | Interface references (`ref<>`, `implements`) to the declaration, also in imported files; `import "x.kif"` to the file |
| `hover` | Interface: header and method list. Method: signature, `default`, method id and signature hash |
| `references` / `rename` / `prepareRename` | Interface and method names across all open documents; new names are validated with the KIF003 rule |
| `completion` | Keywords by context (top level, interface body, foreign class), types after `:`/`->`, interface names after `implements`/`ref<` |
| `foldingRange` | Interfaces, foreign classes, verbatim blocks |
| `formatting` | Re-indents by brace depth (`tabSize`, default 2), strips trailing whitespace; `header`/`code` bodies and comments are left alone |

Imports resolve against open documents first (so unsaved edits count), then disk, relative to the importing file,
then `initializationOptions.includeDirs`.

Not provided: semantic tokens, code actions, incremental sync, workspace-wide indexing of unopened files
(references and rename see open documents only).

Custom request `kif/importM` (`{text, name}` -> `{kif, warnings:[{line,message}]}`) converts FreeBSD `.m` text; used by the editor preview.
Custom request `kif/cxxPreview` (`{uri}` for an open file or `{text, name}`) -> `{cpp, source, errors}` renders the C++ header and source previews.

## Layout

| File | Contents |
| --- | --- |
| `server.py` | `Server` (transport-independent: `handle(message) -> [messages]`) and the stdio framing |
| `features.py` | Pure functions over an analysed `Module`: occurrences, definition, hover, symbols, completion, formatting |
| `__main__.py` | Entry point for `python3 kiflsp` and `python3 -m kiflsp` |
