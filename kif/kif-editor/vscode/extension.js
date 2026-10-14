// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Starts the kif language server (Python, standard library only) and connects it to VS Code.
const fs = require("fs");
const path = require("path");
const vscode = require("vscode");
const { LanguageClient, TransportKind } = require("vscode-languageclient/node");

let client;

// The packaged extension carries the server in ./server; a checkout of the repository uses kif/ two levels up.
function findServerRoot(extensionPath) {
  // A development install is a symlink into ~/.vscode/extensions, so resolve it before walking up to kif/.
  const real = fs.realpathSync(extensionPath);
  const candidates = [path.join(real, "server"), path.resolve(real, "..", "..")];
  return candidates.find((dir) => fs.existsSync(path.join(dir, "kiflsp", "__main__.py")));
}

function activate(context) {
  const cfg = vscode.workspace.getConfiguration("kif.server");
  if (!cfg.get("enabled", true)) {
    return;
  }
  const root = findServerRoot(context.extensionPath);
  if (!root) {
    vscode.window.showWarningMessage(
      `kif: language server files not found (looked from ${context.extensionPath}); only syntax highlighting is active.`
    );
    return;
  }
  const run = {
    command: cfg.get("python", "python3"),
    args: [path.join(root, "kiflsp")],
    transport: TransportKind.stdio,
  };
  client = new LanguageClient(
    "kif",
    "kif language server",
    { run, debug: run },
    {
      documentSelector: [{ scheme: "file", language: "kif" }, { scheme: "untitled", language: "kif" }],
      initializationOptions: { includeDirs: cfg.get("includeDirs", []) },
    }
  );
  client.start();
}

function deactivate() {
  return client ? client.stop() : undefined;
}

module.exports = { activate, deactivate };
