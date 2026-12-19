#!/usr/bin/env python3
"""End-to-end checks for wind-lsp: positions in UTF-16, workspace index,
definition, hover, completion, symbols, references, rename, signature help,
diagnostics."""
import json
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
LSP = os.path.join(HERE, "..", "wind-lsp")
WIND = os.path.abspath(os.path.join(HERE, "..", "..", "bin", "wind"))

LIB = """global str.greeting = "hi"

func.add(int.a, int.b) -> int {
\treturn a + b
}
"""

MAIN = """use lib

// комментарий на русском
func.main() {
\tstr.msg = "😀" + greeting
\tint.res = add(1, 2)
\tint.q = add(3, 4)
\tint.r = add(5, 6)
}
"""


def u16col(line, substring):
    """UTF-16 column of substring start in line."""
    idx = line.index(substring)
    return len(line[:idx].encode("utf-16-le")) // 2


class Client:
    def __init__(self, cwd):
        self.p = subprocess.Popen([LSP, WIND], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, cwd=cwd)

    def send(self, obj):
        data = json.dumps(obj).encode()
        self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(data) + data)
        self.p.stdin.flush()

    def recv(self):
        headers = b""
        while b"\r\n\r\n" not in headers:
            ch = self.p.stdout.read(1)
            if not ch:
                raise EOFError("server closed")
            headers += ch
        length = 0
        for h in headers.decode().split("\r\n"):
            if h.lower().startswith("content-length:"):
                length = int(h.split(":", 1)[1].strip())
        body = self.p.stdout.read(length)
        return json.loads(body)

    def request(self, rid, method, params):
        self.send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params})
        while True:
            msg = self.recv()
            if msg.get("id") == rid:
                return msg
            # drop diagnostics / notifications while waiting

    def notify(self, method, params):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def wait_diagnostics(self, uri):
        while True:
            msg = self.recv()
            if msg.get("method") == "textDocument/publishDiagnostics" and \
                    msg["params"]["uri"] == uri:
                return msg["params"]["diagnostics"]


fails = 0


def check(cond, what):
    global fails
    if not cond:
        fails += 1
        print("FAIL:", what, file=sys.stderr)


def main():
    tmp = tempfile.mkdtemp(prefix="windlsp_")
    try:
        libp = os.path.join(tmp, "lib.wnd")
        mainp = os.path.join(tmp, "main.wnd")
        with open(libp, "w", encoding="utf-8") as f:
            f.write(LIB)
        with open(mainp, "w", encoding="utf-8") as f:
            f.write(MAIN)
        lib_uri = "file://" + libp
        main_uri = "file://" + mainp
        c = Client(tmp)
        r = c.request(1, "initialize", {"processId": os.getpid(),
                                       "rootUri": "file://" + tmp, "capabilities": {}})
        caps = r["result"]["capabilities"]
        for key in ("definitionProvider", "referencesProvider", "renameProvider",
                    "hoverProvider", "signatureHelpProvider", "workspaceSymbolProvider"):
            check(bool(caps.get(key)), f"capability {key}")
        c.notify("initialized", {})

        c.notify("textDocument/didOpen", {"textDocument": {
            "uri": main_uri, "languageId": "wind", "version": 1, "text": MAIN}})
        diags = c.wait_diagnostics(main_uri)
        check(isinstance(diags, list), "diagnostics is a list")

        lines = MAIN.split("\n")
        call_line = 5
        call_text = lines[call_line]
        call_col = u16col(call_text, "add")
        # The emoji line exercises UTF-16 columns: byte offset != UTF-16 offset.
        greet_line = 4
        greet_text = lines[greet_line]
        greet_col = u16col(greet_text, "greeting")
        check(greet_col != len(greet_text[:greet_text.index("greeting")].encode("utf-8")),
              "emoji line really exercises UTF-16 offsets")

        r = c.request(2, "textDocument/definition", {
            "textDocument": {"uri": main_uri},
            "position": {"line": greet_line, "character": greet_col + 2}})
        res = r.get("result")
        check(res is not None and res["uri"] == lib_uri, "definition of greeting jumps to lib.wnd")
        if res:
            check(res["range"]["start"] == {"line": 0, "character": 11},
                  "definition points at greeting in global declaration")

        r = c.request(3, "textDocument/hover", {
            "textDocument": {"uri": main_uri},
            "position": {"line": greet_line, "character": greet_col + 2}})
        val = (r.get("result") or {}).get("contents", {}).get("value", "")
        check("global str.greeting" in val, "hover on greeting shows the global")

        r = c.request(20, "textDocument/definition", {
            "textDocument": {"uri": main_uri},
            "position": {"line": call_line, "character": call_col + 1}})
        res = r.get("result")
        check(res is not None and res["uri"] == lib_uri, "definition of add jumps to lib.wnd")
        if res:
            check(res["range"]["start"] == {"line": 2, "character": 5},
                  "definition points at add in func.add")

        r = c.request(21, "textDocument/hover", {
            "textDocument": {"uri": main_uri},
            "position": {"line": call_line, "character": call_col + 1}})
        val = (r.get("result") or {}).get("contents", {}).get("value", "")
        check("func.add(int.a, int.b)" in val, "hover shows signature")

        r = c.request(4, "textDocument/completion", {
            "textDocument": {"uri": main_uri},
            "position": {"line": call_line, "character": 2}})
        labels = [i["label"] for i in r["result"]]
        check("add" in labels, "completion lists workspace function add")
        check("main" in labels, "completion lists local function main")
        check("greeting" in labels, "completion lists workspace global greeting")

        r = c.request(5, "textDocument/documentSymbol", {"textDocument": {"uri": main_uri}})
        names = [s["name"] for s in r["result"]]
        check(names == ["main"], f"documentSymbol lists main (got {names})")
        r = c.request(51, "textDocument/documentSymbol", {"textDocument": {"uri": lib_uri}})
        check(sorted(s["name"] for s in r["result"]) == ["add", "greeting"],
              "documentSymbol on lib lists add and greeting")

        r = c.request(6, "workspace/symbol", {"query": "add"})
        ws = [s["name"] for s in r["result"]]
        check(ws == ["add"], "workspace/symbol finds add")
        r = c.request(60, "workspace/symbol", {"query": "greet"})
        check([s["name"] for s in r["result"]] == ["greeting"], "workspace/symbol finds greeting")

        r = c.request(7, "textDocument/references", {
            "textDocument": {"uri": main_uri},
            "position": {"line": call_line, "character": call_col + 1},
            "context": {"includeDeclaration": True}})
        refs = r["result"]
        check(len(refs) == 4, f"references count 4 (got {len(refs)})")
        check(any(x["uri"] == lib_uri for x in refs), "references include declaration in lib")
        main_refs = [x for x in refs if x["uri"] == main_uri]
        check(all(x["range"]["start"]["line"] in (5, 6, 7) for x in main_refs),
              "references in main have right lines")
        for x in main_refs:
            ln = x["range"]["start"]["line"]
            check(x["range"]["start"]["character"] == u16col(lines[ln], "add"),
                  f"reference column on line {ln} is UTF-16")

        r = c.request(8, "textDocument/references", {
            "textDocument": {"uri": main_uri},
            "position": {"line": call_line, "character": call_col + 1},
            "context": {"includeDeclaration": False}})
        check(len(r["result"]) == 3, "references without declaration = 3")

        r = c.request(9, "textDocument/rename", {
            "textDocument": {"uri": main_uri},
            "position": {"line": call_line, "character": call_col + 1},
            "newName": "plus"})
        changes = { } if r.get("result") is None else r["result"]["changes"]
        check(set(changes.keys()) == {lib_uri, main_uri}, "rename touches both files")
        if changes:
            check(len(changes[lib_uri]) == 1, "rename edits declaration once")
            check(len(changes[main_uri]) == 3, "rename edits 3 call sites")
            check(all(e["newText"] == "plus" for e in changes[main_uri]), "newText applied")

        bad = c.request(10, "textDocument/rename", {
            "textDocument": {"uri": main_uri},
            "position": {"line": call_line, "character": call_col + 1},
            "newName": "1bad name"})
        check("error" in bad, "invalid rename returns an error")

        # signature help: cursor right after "add(1, " on the call line
        sig_col = u16col(call_text, "add(1, ") + len("add(1, ")
        r = c.request(11, "textDocument/signatureHelp", {
            "textDocument": {"uri": main_uri},
            "position": {"line": call_line, "character": sig_col}})
        sig = r.get("result")
        check(sig is not None, "signatureHelp result")
        if sig:
            check(sig["activeParameter"] == 1, "activeParameter is 1 after comma")
            params = sig["signatures"][0]["parameters"]
            check(len(params) == 2, "two parameters in signature")

        # Diagnostics with a real error on a new file.
        bad_text = 'func.bad() {\n\tint.x = "a" + 1\n}\n'
        badp = os.path.join(tmp, "bad.wnd")
        with open(badp, "w", encoding="utf-8") as f:
            f.write(bad_text)
        bad_uri = "file://" + badp
        c.notify("textDocument/didOpen", {"textDocument": {
            "uri": bad_uri, "languageId": "wind", "version": 1, "text": bad_text}})
        diags = c.wait_diagnostics(bad_uri)
        check(len(diags) >= 1, f"error diagnostics published (got {len(diags)})")
        if diags:
            d = diags[0]
            check(d["range"]["start"]["line"] == 1, "diagnostic line 1 (0-based)")

        # Unknown request must not hang.
        r = c.request(12, "textDocument/unknownMethod", {})
        check("error" in r and r["error"]["code"] == -32601, "unknown method returns error")

        r = c.request(13, "shutdown", None)
        check(r.get("result", "missing") is None, "shutdown")
        c.notify("exit", {})
        c.p.wait(timeout=5)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    if fails:
        print(f"{fails} checks failed", file=sys.stderr)
        return 1
    print("all lsp checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
