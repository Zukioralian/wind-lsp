const { LanguageClient } = require("vscode-languageclient/node");
let client;

function activate(context) {
  client = new LanguageClient(
    "wind-lsp",
    "Wind LSP",
    { command: "wind-lsp", args: [] },
    { documentSelector: [{ scheme: "file", language: "wind" }] }
  );
  client.start();
}

function deactivate() {
  return client ? client.stop() : undefined;
}

module.exports = { activate, deactivate };
