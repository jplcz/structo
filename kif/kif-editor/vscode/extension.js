// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Starts the kif language server (Python, standard library only) and connects it to VS Code.
const fs = require("fs");
const path = require("path");
const vscode = require("vscode");
const { LanguageClient, TransportKind } = require("vscode-languageclient/node");

let client;
let clientReady;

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
  clientReady = client.start();
  registerImporter(context);
}

// ---- FreeBSD .m import ----------------------------------------------------------------------------------

// Asks the server to convert .m text; the server must be running, so wait for the client first.
async function importM(doc) {
  await clientReady;
  return client.sendRequest("kif/importM", { text: doc.getText(), name: path.basename(doc.fileName) });
}

function registerImporter(context) {
  const emitter = new vscode.EventEmitter();
  const cache = new Map(); // preview uri -> last converted text

  const provider = {
    onDidChange: emitter.event,
    provideTextDocumentContent(uri) {
      return cache.get(uri.toString()) ?? "";
    },
  };
  context.subscriptions.push(vscode.workspace.registerTextDocumentContentProvider("kif-preview", provider));

  const previewUri = (doc) =>
    vscode.Uri.from({ scheme: "kif-preview", path: doc.uri.path.replace(/\.m$/, ".kif"), query: doc.uri.toString() });

  async function refresh(doc) {
    const uri = previewUri(doc);
    try {
      const res = await importM(doc);
      cache.set(uri.toString(), res.kif);
    } catch (e) {
      cache.set(uri.toString(), `# import failed: ${e.message ?? e}\n`);
    }
    emitter.fire(uri);
  }

  // One preview document holds both generated files: the header, then the source (code {} and default proxies).
  const cppUri = (doc) =>
    vscode.Uri.from({
      scheme: "kif-preview",
      path: doc.uri.path.replace(/(_if)?\.(kif|m)$/, "_if.hpp+cpp"),
      query: doc.uri.toString(),
    });

  // A .kif document is rendered from the server's copy (so imports resolve); a .m file is converted first.
  async function refreshCpp(doc) {
    const uri = cppUri(doc);
    try {
      await clientReady;
      let params = { uri: doc.uri.toString() };
      if (doc.fileName.endsWith(".m")) {
        params = { text: (await importM(doc)).kif, name: path.basename(doc.fileName).replace(/\.m$/, ".kif") };
      }
      const res = await client.sendRequest("kif/cxxPreview", params);
      const warn = res.errors ? `// ${res.errors} error(s) in the .kif source; the preview may be incomplete\n` : "";
      const bar = "// " + "=".repeat(76) + "\n";
      cache.set(uri.toString(), `${warn}${res.cpp}\n${bar}\n${res.source}`);
    } catch (e) {
      cache.set(uri.toString(), `// preview failed: ${e.message ?? e}\n`);
    }
    emitter.fire(uri);
  }

  const activeM = () => {
    const doc = vscode.window.activeTextEditor?.document;
    return doc && doc.fileName.endsWith(".m") ? doc : undefined;
  };

  context.subscriptions.push(
    vscode.commands.registerCommand("kif.previewFromM", async (resource) => {
      const doc = resource ? await vscode.workspace.openTextDocument(resource) : activeM();
      if (!doc) {
        vscode.window.showInformationMessage("kif: open a FreeBSD .m file first.");
        return;
      }
      await refresh(doc);
      const view = await vscode.workspace.openTextDocument(previewUri(doc));
      await vscode.languages.setTextDocumentLanguage(view, "kif");
      await vscode.window.showTextDocument(view, { viewColumn: vscode.ViewColumn.Beside, preserveFocus: true, preview: true });
    }),
    vscode.commands.registerCommand("kif.convertMToKif", async (resource) => {
      const doc = resource ? await vscode.workspace.openTextDocument(resource) : activeM();
      if (!doc) {
        vscode.window.showInformationMessage("kif: open a FreeBSD .m file first.");
        return;
      }
      const res = await importM(doc);
      const target = vscode.Uri.file(doc.fileName.replace(/\.m$/, ".kif"));
      await vscode.workspace.fs.writeFile(target, Buffer.from(res.kif, "utf8"));
      // Like makeobjops (which emits _if.c), also write the C++ source with code {} and the default proxies.
      const cpp = await client.sendRequest("kif/cxxPreview", { text: res.kif, name: path.basename(target.fsPath) });
      const cppTarget = vscode.Uri.file(target.fsPath.replace(/(_if)?\.kif$/, "_if.cpp"));
      await vscode.workspace.fs.writeFile(cppTarget, Buffer.from(cpp.source, "utf8"));
      await vscode.window.showTextDocument(target, { viewColumn: vscode.ViewColumn.Beside });
      vscode.window.showInformationMessage(`kif: wrote ${path.basename(target.fsPath)} and ${path.basename(cppTarget.fsPath)} (${res.warnings.length} note(s)).`);
    }),
    vscode.commands.registerCommand("kif.previewCpp", async (resource) => {
      const doc = resource
        ? await vscode.workspace.openTextDocument(resource)
        : vscode.window.activeTextEditor?.document;
      if (!doc || !/\.(kif|m)$/.test(doc.fileName)) {
        vscode.window.showInformationMessage("kif: open a .kif or FreeBSD .m file first.");
        return;
      }
      await refreshCpp(doc);
      const view = await vscode.workspace.openTextDocument(cppUri(doc));
      await vscode.languages.setTextDocumentLanguage(view, "cpp");
      await vscode.window.showTextDocument(view, { viewColumn: vscode.ViewColumn.Beside, preserveFocus: true, preview: true });
    }),
    vscode.workspace.onDidChangeTextDocument((e) => {
      if (/\.(kif|m)$/.test(e.document.fileName) && cache.has(cppUri(e.document).toString())) {
        refreshCpp(e.document);
      }
    }),
    vscode.workspace.onDidChangeTextDocument((e) => {
      if (e.document.fileName.endsWith(".m") && cache.has(previewUri(e.document).toString())) {
        refresh(e.document);
      }
    })
  );
}

function deactivate() {
  return client ? client.stop() : undefined;
}

module.exports = { activate, deactivate };
