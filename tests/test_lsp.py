#!/usr/bin/env python3
"""End-to-end checks for wind-lsp: positions in UTF-16, workspace index,
definition, hover, completion, symbols, references, rename, signature help,
diagnostics."""
import json
import os
from pathlib import Path
import re
import shutil
import xml.etree.ElementTree as ET
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
LSP = os.path.join(HERE, "..", "wind-lsp")
WIND = os.environ.get("WIND", os.path.abspath(os.path.join(HERE, "..", "..", "bin", "wind")))
if os.path.sep in WIND:
    WIND = os.path.abspath(WIND)

THREADS = """/*
worker func.hidden() { }
*/
struct.Point { int.x }
interface.Value { func.get() -> int }
class.Box : Value {
    constructor() { }
    func.get() -> int { return 1 }
}
global Channel<unique<int.list>>.messages = thread.channel(4)
global Atomic<bool>.ready = thread.atomic(false)
global var n = 0
worker func.double(int.x) -> int { return x + x }
var job = thread.spawn(double, 21)
console.print(job.join())
Mutex<int>.gate = thread.mutex(0)
Atomic<bool>.flag = thread.atomic(false)
var changed = thread.condvar()
with lock gate as value {
    value += 1
    flag.store(true)
    changed.notify_all()
}
func.count(borrow<int.list>.data) -> int { return data.len }
unique<int.list>.numbers = [1, 2]
console.print(count(numbers))
frozen<int.list>.snapshot = freeze(move(numbers))
console.print("func.fake()") // global int.nope
"""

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
    def __init__(self, cwd, env=None):
        full_env = dict(os.environ)
        if env:
            full_env.update(env)
        self.p = subprocess.Popen([LSP, WIND], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, cwd=cwd, env=full_env)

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


def check_grammars():
    editors = Path(HERE).parent / "editors"
    kate = ET.parse(editors / "kate/wind.xml")
    words = {item.text for item in kate.findall(".//list/item")}
    vscode = json.loads((editors / "vscode/syntaxes/wind.tmLanguage.json").read_text())
    patterns = [re.compile(p["match"]) for p in vscode["patterns"] if "match" in p]
    for word in "worker with lock as unique borrow borrow_mut frozen Channel Atomic Mutex Condvar u32 u8".split():
        check(word in words, f"Kate highlights {word}")
        check(any(p.fullmatch(word) for p in patterns), f"VS Code highlights {word}")


def check_threads(c, tmp):
    uri = (Path(tmp) / "threads.wnd").as_uri()
    doc = {"uri": uri}
    c.notify("textDocument/didOpen", {"textDocument": {
        **doc, "languageId": "wind", "version": 1, "text": THREADS}})
    diags = c.wait_diagnostics(uri)
    check(diags == [], f"Wind 4 Hosted sample: {diags}")
    result = c.request(70, "textDocument/documentSymbol", {"textDocument": doc})["result"]
    symbols = {s["name"]: s for s in result}
    check(not {"hidden", "fake", "nope"}.intersection(symbols), "skip comments and strings")
    for name, kind in [("Point", 23), ("Box", 5), ("Value", 11), ("messages", 13),
                       ("ready", 13), ("n", 13), ("double", 12)]:
        check(symbols.get(name, {}).get("kind") == kind, f"symbol kind for {name}")
    check(symbols.get("double", {}).get("detail") == "worker func.double(int.x) -> int",
          "worker signature preserved")
    check(symbols.get("messages", {}).get("detail") == "global Channel<unique<int.list>>.messages",
          "nested shared type preserved")
    for rid, prefix, expected in [(71, "thread.sp", "spawn("), (72, "job.", "join()"),
                                  (73, "console.", "print("), (74, "flag.", "store(")]:
        before = THREADS.split(prefix, 1)[0] + prefix
        pos = {"line": before.count("\n"), "character": len(before.split("\n")[-1])}
        result = c.request(rid, "textDocument/completion", {"textDocument": doc, "position": pos})
        labels = {item["label"] for item in result["result"]}
        check(expected in labels and "thread.spawn(" not in labels, f"completion after {prefix}")

    def change(version, text):
        c.notify("textDocument/didChange", {"textDocument": {**doc, "version": version},
                                            "contentChanges": [{"text": text}]})
        return c.wait_diagnostics(uri)

    for version, (text, code, token) in enumerate([
            (THREADS + 'console.print("😀" + str(job.join()))', "W2004", "j"),
            ('console.print("😀Привет") -> bad', "W1002", "->"),
            ('func.bad() -> int { return "😀" }', "W2001", '"😀"')], 2):
        diags = change(version, text + "\n")
        check(len(diags) == 1 and diags[0].get("code") == code, f"{code}: {diags}")
        if diags:
            line = text.count("\n")
            start = u16col(text.split("\n")[-1], token)
            end = start + len(token.encode("utf-16-le")) // 2
            check(diags[0]["range"] == {"start": {"line": line, "character": start},
                                        "end": {"line": line, "character": end}},
                  f"{code} UTF-16 range: {diags}")
    check(change(5, THREADS) == [], "fixed buffer clears diagnostics")


def check_formatting(c, tmp):
    uri = (Path(tmp) / "fmt.wnd").as_uri()
    messy = ("func.main() {\n"
             "int.x = 1   \n"
             "        if x > 0 {\n"
             "console.print(\"{ not a brace }\") // }\n"
             "} else {\n"
             "console.print(0)\n"
             "}\n"
             "}")
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": "wind", "version": 1, "text": messy}})
    c.wait_diagnostics(uri)
    r = c.request(80, "textDocument/formatting", {
        "textDocument": {"uri": uri},
        "options": {"tabSize": 4, "insertSpaces": True}})
    edits = r["result"]
    check(len(edits) == 1, f"formatting returns one edit (got {edits})")
    if edits:
        expected = ("func.main() {\n"
                    "    int.x = 1\n"
                    "    if x > 0 {\n"
                    "        console.print(\"{ not a brace }\") // }\n"
                    "    } else {\n"
                    "        console.print(0)\n"
                    "    }\n"
                    "}")
        check(edits[0]["newText"] == expected,
              f"formatted text (got {edits[0]['newText']!r})")
        check(edits[0]["range"]["start"] == {"line": 0, "character": 0},
              "formatting edit starts at document start")
    r = c.request(81, "textDocument/rangeFormatting", {
        "textDocument": {"uri": uri},
        "range": {"start": {"line": 1, "character": 0},
                  "end": {"line": 2, "character": 5}},
        "options": {"tabSize": 2, "insertSpaces": True}})
    edits = r["result"]
    check(len(edits) == 1 and edits[0]["newText"] == "  int.x = 1\n  if x > 0 {",
          f"range formatting indents only the range (got {edits})")
    r = c.request(82, "textDocument/formatting", {
        "textDocument": {"uri": uri},
        "options": {"tabSize": 4, "insertSpaces": False}})
    edits = r["result"]
    check(edits and "\tint.x = 1" in edits[0]["newText"],
          "tab indentation when insertSpaces is false")


def check_highlight_folding(c, tmp):
    uri = (Path(tmp) / "fold.wnd").as_uri()
    text = ("// first\n"
            "// second\n"
            "/* block\n"
            "   comment */\n"
            "global int.total = 0\n"
            "func.main() {\n"
            "    total = total + 1\n"
            "    if total > 0 {\n"
            "        console.print(total)\n"
            "        console.print(\"{\")\n"
            "    }\n"
            "}\n")
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": "wind", "version": 1, "text": text}})
    c.wait_diagnostics(uri)
    r = c.request(83, "textDocument/documentHighlight", {
        "textDocument": {"uri": uri},
        "position": {"line": 6, "character": 5}})
    kinds = {(h["range"]["start"]["line"], h["range"]["start"]["character"]): h["kind"]
             for h in r["result"]}
    check(kinds.get((4, 11)) == 3, f"highlight marks declaration as write (got {kinds})")
    check(kinds.get((6, 4)) == 2 and kinds.get((6, 12)) == 2,
          "highlight marks uses as read")
    check(len(kinds) == 5, f"highlight count (got {kinds})")
    r = c.request(84, "textDocument/foldingRange", {"textDocument": {"uri": uri}})
    folds = {(f["startLine"], f["endLine"], f.get("kind")) for f in r["result"]}
    check((5, 10, None) in folds, f"function fold (got {folds})")
    check((7, 9, None) in folds, "nested block fold")
    check((0, 1, "comment") in folds, "line comment fold")
    check((2, 3, "comment") in folds, "block comment fold")


def check_semantic_tokens(c, tmp):
    uri = (Path(tmp) / "sem.wnd").as_uri()
    text = ("global int.total = 0 // sum\n"
            "func.main() {\n"
            "    str.label = \"x\"\n"
            "    total = total + 42\n"
            "    console.print(label)\n"
            "}\n")
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": "wind", "version": 1, "text": text}})
    c.wait_diagnostics(uri)
    r = c.request(85, "textDocument/semanticTokens/full", {"textDocument": {"uri": uri}})
    data = r["result"]["data"]
    check(len(data) % 5 == 0 and data, "semantic token data is quintuples")
    legend = ["keyword", "type", "function", "variable", "property",
              "string", "number", "comment"]
    tokens = []
    line = col = 0
    lines = text.split("\n")
    for i in range(0, len(data), 5):
        dline, dcol, length, ttype, mods = data[i:i + 5]
        line += dline
        col = col + dcol if dline == 0 else dcol
        tokens.append((lines[line][col:col + length], legend[ttype], mods, line, col))
    by_word = {}
    for word, ttype, mods, ln, cl in tokens:
        by_word.setdefault(word, []).append((ttype, mods))
    check(by_word.get("global", [()])[0][0] == "keyword", f"keyword token (got {tokens})")
    check(by_word.get("int", [()])[0][0] == "type", "type token")
    check(("variable", 1) in by_word.get("total", []), "declaration modifier on total")
    check(by_word.get('"x"', [()])[0][0] == "string", "string token")
    check(by_word.get("42", [()])[0][0] == "number", "number token")
    check(by_word.get("// sum", [()])[0][0] == "comment", "comment token")
    check(by_word.get("print", [()])[0][0] == "function", "method call token")
    check(by_word.get("main", [()])[0][0] == "function", "function declaration token")
    r = c.request(86, "textDocument/semanticTokens/range", {
        "textDocument": {"uri": uri},
        "range": {"start": {"line": 3, "character": 0},
                  "end": {"line": 3, "character": 20}}})
    data = r["result"]["data"]
    check(data and data[0] == 3, f"range tokens start at line 3 (got {data})")


def check_code_actions(c, tmp):
    uri = (Path(tmp) / "fix.wnd").as_uri()
    text = ("global int.count = 0\n"
            "func.main() {\n"
            "    console.print(cuont)\n"
            "}\n")
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": "wind", "version": 1, "text": text}})
    diags = c.wait_diagnostics(uri)
    check(len(diags) >= 1, f"fix sample diagnostics (got {diags})")
    r = c.request(87, "textDocument/codeAction", {
        "textDocument": {"uri": uri},
        "range": {"start": {"line": 2, "character": 18},
                  "end": {"line": 2, "character": 23}},
        "context": {"diagnostics": diags}})
    actions = {a["title"]: a for a in r["result"]}
    check("Declare variable 'cuont'" in actions,
          f"declare quick fix (got {list(actions)})")
    check("Change to 'count'" in actions, "near miss quick fix")
    # The compiler stops at the first error, so the JSON sample is separate.
    uri2 = (Path(tmp) / "fix2.wnd").as_uri()
    text2 = ("func.main() {\n"
             "    var root = json.decode(\"{}\")\n"
             "    str.s = root.get(\"a\").str(1)\n"
             "    console.print(s)\n"
             "}\n")
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri2, "languageId": "wind", "version": 1, "text": text2}})
    diags2 = c.wait_diagnostics(uri2)
    r = c.request(89, "textDocument/codeAction", {
        "textDocument": {"uri": uri2},
        "range": {"start": {"line": 2, "character": 25},
                  "end": {"line": 2, "character": 28}},
        "context": {"diagnostics": diags2}})
    actions2 = {a["title"]: a for a in r["result"]}
    check("Remove arguments" in actions2,
          f"remove arguments quick fix (got {list(actions2)}, diags {diags2})")
    if "Declare variable 'cuont'" in actions:
        edit = actions["Declare variable 'cuont'"]["edit"]["changes"][uri][0]
        check(edit["newText"] == "    var cuont = 0\n",
              f"declare edit text (got {edit})")
    if "Remove arguments" in actions2:
        edit = actions2["Remove arguments"]["edit"]["changes"][uri2][0]
        check(edit["newText"] == "" and edit["range"]["start"]["line"] == 2,
              f"remove arguments edit (got {edit})")
    r = c.request(88, "textDocument/codeAction", {
        "textDocument": {"uri": uri},
        "range": {"start": {"line": 0, "character": 0},
                  "end": {"line": 0, "character": 0}},
        "context": {"diagnostics": [], "only": ["source"]}})
    check(all(a["kind"] == "source" for a in r["result"]),
          "only source actions when requested")


def check_packages(tmp):
    proj = Path(tmp) / "proj"
    proj.mkdir()
    store = Path(tmp) / "store"
    pure_sha = "a" * 64
    native_sha = "b" * 64
    pure_dir = store / "objects" / "sha256" / pure_sha
    pure_dir.mkdir(parents=True)
    (pure_dir / "mylib.wnd").write_text(
        "func.triple(int.x) -> int { return x * 3 }\n"
        "global int.answer = 42\n")
    (pure_dir / "wind.toml").write_text(
        'schema = 1\n[package]\nname = "mylib"\nversion = "0.1.0"\n'
        'type = "pure"\nentry = "mylib.wnd"\n')
    native_dir = store / "objects" / "sha256" / native_sha
    native_dir.mkdir(parents=True)
    (native_dir / "wind.toml").write_text(
        'schema = 2\n[package]\nname = "demo"\ntype = "native"\n'
        '[native]\nschema = 1\nmode = "manual"\nheaders = ["demo.h"]\n'
        'functions = [\n'
        '  {name="demo_add", symbol="demo_add", params=["int", "int"], '
        'result="int", threading="thread_safe"},\n]\n')
    (proj / "wind.lock").write_text(
        'schema = 2\n\n[roots]\n'
        f'mylib = "sha256:{pure_sha}"\ndemo = "sha256:{native_sha}"\n\n'
        '[[package]]\nname = "mylib"\nversion = "0.1.0"\n'
        f'source = "local:sha256:{pure_sha}"\nsha256 = "{pure_sha}"\n'
        'target = "any"\nentry = "mylib.wnd"\n\n'
        '[[package]]\nname = "demo"\nversion = "0.1.0"\n'
        f'source = "local:sha256:{native_sha}"\nsha256 = "{native_sha}"\n'
        'target = "x86_64-linux-gnu"\n')
    main_text = ("use mylib\nuse demo\n"
                 "console.print(triple(14))\n"
                 "console.print(demo_add(1, 2))\n")
    (proj / "main.wnd").write_text(main_text)
    c = Client(str(proj), env={"WNDPKG_STORE": str(store)})
    try:
        c.request(1, "initialize", {"rootUri": proj.as_uri(), "capabilities": {}})
        uri = (proj / "main.wnd").as_uri()
        c.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "languageId": "wind", "version": 1, "text": main_text}})
        c.wait_diagnostics(uri)
        r = c.request(2, "textDocument/completion", {
            "textDocument": {"uri": uri},
            "position": {"line": 2, "character": 0}})
        labels = {item["label"] for item in r["result"]}
        check({"triple", "answer", "demo_add", "mylib", "demo"} <= labels,
              f"package completion (got {sorted(labels)})")
        r = c.request(3, "textDocument/definition", {
            "textDocument": {"uri": uri},
            "position": {"line": 2, "character": 15}})
        res = r.get("result") or {}
        check(res.get("uri", "").endswith("mylib.wnd"),
              f"definition jumps into package snapshot (got {res})")
        r = c.request(4, "textDocument/hover", {
            "textDocument": {"uri": uri},
            "position": {"line": 3, "character": 16}})
        val = (r.get("result") or {}).get("contents", {}).get("value", "")
        check("demo_add" in val and "thread_safe" in val,
              f"native hover shows threading (got {val!r})")
        r = c.request(5, "textDocument/rename", {
            "textDocument": {"uri": uri},
            "position": {"line": 2, "character": 15},
            "newName": "quadruple"})
        changes = (r.get("result") or {}).get("changes", {})
        check(set(changes.keys()) == {uri},
              f"rename does not edit package files (got {list(changes)})")
        r = c.request(6, "shutdown", None)
        c.notify("exit", {})
        c.p.wait(timeout=5)
    finally:
        if c.p.poll() is None:
            c.p.kill()


def check_scope(c, tmp):
    uri = (Path(tmp) / "scope.wnd").as_uri()
    text = ("global int.total = 0\n"          # 0
            "func.a() {\n"                    # 1
            "    int.total = 1\n"             # 2 local
            "    console.print(total)\n"      # 3 local use
            "}\n"                             # 4
            "func.b(int.total) -> int {\n"     # 5 parameter
            "    return total\n"              # 6 parameter use
            "}\n"                             # 7
            "func.c() {\n"                    # 8
            "    console.print(total)\n"      # 9 global use
            "}\n"                             # 10
            "func.d() {\n"                    # 11
            "    int.x = 1\n"                 # 12 outer
            "    if x > 0 {\n"                # 13
            "        int.x = 2\n"             # 14 inner
            "        console.print(x)\n"      # 15 inner use
            "    }\n"                         # 16
            "    console.print(x)\n"          # 17 outer use
            "}\n")                            # 18
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": "wind", "version": 1, "text": text}})
    c.wait_diagnostics(uri)

    def rename(rid, line, character, new):
        r = c.request(rid, "textDocument/rename", {
            "textDocument": {"uri": uri},
            "position": {"line": line, "character": character},
            "newName": new})
        changes = (r.get("result") or {}).get("changes", {})
        return sorted(e["range"]["start"]["line"]
                      for edits in changes.values() for e in edits)

    check(rename(90, 9, 19, "sum") == [0, 9],
          "global rename skips shadowed locals and parameters")
    check(rename(91, 3, 19, "local_total") == [2, 3],
          "local rename stays in its function")
    check(rename(92, 6, 12, "amount") == [5, 6],
          "parameter rename covers declaration and use")
    check(rename(93, 17, 19, "y") == [12, 13, 17],
          "outer rename skips the shadowing inner block")
    check(rename(94, 15, 23, "z") == [14, 15],
          "inner rename stays in the inner block")
    r = c.request(95, "textDocument/references", {
        "textDocument": {"uri": uri},
        "position": {"line": 9, "character": 19},
        "context": {"includeDeclaration": True}})
    lines = sorted(x["range"]["start"]["line"] for x in r["result"]
                   if x["uri"] == uri)
    check(lines == [0, 9], f"global references are scope aware (got {lines})")
    r = c.request(96, "textDocument/prepareRename", {
        "textDocument": {"uri": uri},
        "position": {"line": 3, "character": 19}})
    check((r.get("result") or {}).get("placeholder") == "total",
          f"prepareRename on a local (got {r})")
    r = c.request(97, "textDocument/prepareRename", {
        "textDocument": {"uri": uri},
        "position": {"line": 3, "character": 6}})
    check("error" in r, "prepareRename rejects an unknown name")


def main():
    check_grammars()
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
                    "hoverProvider", "signatureHelpProvider", "workspaceSymbolProvider",
                    "documentFormattingProvider", "documentRangeFormattingProvider",
                    "documentHighlightProvider", "foldingRangeProvider",
                    "semanticTokensProvider", "codeActionProvider"):
            check(bool(caps.get(key)), f"capability {key}")
        c.notify("initialized", {})

        c.notify("textDocument/didOpen", {"textDocument": {
            "uri": main_uri, "languageId": "wind", "version": 1, "text": MAIN}})
        diags = c.wait_diagnostics(main_uri)
        check(diags == [], f"valid project has no errors: {diags}")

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
        for label in ("worker func.", "thread.spawn(", "with lock ", "borrow_mut<", "freeze(",
                      "Atomic<", "Channel<", "take ", "console.print(", "u8.", "u32."):
            check(label in labels, f"Wind 4 completion {label}")
        check(not any(label.startswith(("terminal.", "c.import")) for label in labels),
              "obsolete syntax not suggested")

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
            check(d.get("code") == "W2002" and d["range"] == {
                "start": {"line": 1, "character": 1}, "end": {"line": 1, "character": 4}},
                "missing compiler end range falls back to identifier")

        # Wind 4.1.0 rejects arguments to JSON value methods.
        json_text = ('func.main() {\n\tvar root = json.decode("{}")\n'
                     '\tstr.s = root.get("a").str(1)\n\tconsole.print(s)\n}\n')
        jsonp = os.path.join(tmp, "json_arg.wnd")
        with open(jsonp, "w", encoding="utf-8") as f:
            f.write(json_text)
        json_uri = "file://" + jsonp
        c.notify("textDocument/didOpen", {"textDocument": {
            "uri": json_uri, "languageId": "wind", "version": 1,
            "text": json_text}})
        diags = c.wait_diagnostics(json_uri)
        check(any(d.get("code") == "W2002" and
                  "expects no arguments" in d.get("message", "")
                  for d in diags),
              f"JSON method argument diagnostic published (got {diags})")

        check_threads(c, tmp)
        check_formatting(c, tmp)
        check_highlight_folding(c, tmp)
        check_semantic_tokens(c, tmp)
        check_code_actions(c, tmp)
        check_packages(tmp)
        check_scope(c, tmp)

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
