#!/usr/bin/env python3
"""Checks that need no real wind binary: a missing compiler, a compiler
that floods diagnostics, paths with spaces, string request ids, and many
open/close cycles."""
import json
import os
import select
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
LSP = os.path.join(HERE, "..", "wind-lsp")

fails = 0


def check(cond, what):
    global fails
    if not cond:
        fails += 1
        print("FAIL:", what, file=sys.stderr)


class Client:
    def __init__(self, wind, cwd):
        self.p = subprocess.Popen([LSP, wind], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, cwd=cwd)
        self.buf = b""

    def send(self, obj):
        data = json.dumps(obj).encode()
        self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(data) + data)
        self.p.stdin.flush()

    def recv(self, timeout=15):
        while b"\r\n\r\n" not in self.buf:
            self._fill(timeout)
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        length = 0
        for h in head.decode().split("\r\n"):
            if h.lower().startswith("content-length:"):
                length = int(h.split(":", 1)[1].strip())
        while len(self.buf) < length:
            self._fill(timeout)
        body, self.buf = self.buf[:length], self.buf[length:]
        return json.loads(body)

    def _fill(self, timeout):
        r, _, _ = select.select([self.p.stdout], [], [], timeout)
        if not r:
            raise TimeoutError("server did not answer in time")
        chunk = os.read(self.p.stdout.fileno(), 65536)
        if not chunk:
            raise EOFError("server closed")
        self.buf += chunk

    def request(self, rid, method, params):
        self.send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params})
        while True:
            msg = self.recv()
            if msg.get("id") == rid:
                return msg

    def notify(self, method, params):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def wait_diagnostics(self, uri):
        while True:
            msg = self.recv()
            if msg.get("method") == "textDocument/publishDiagnostics" and \
                    msg["params"]["uri"] == uri:
                return msg["params"]["diagnostics"]

    def close(self):
        self.request(999, "shutdown", None)
        self.notify("exit", {})
        self.p.wait(timeout=5)


def write_fake_wind(path, body):
    Path(path).write_text("#!/usr/bin/env python3\n" + body)
    os.chmod(path, 0o755)
    return path


LIB = "func.add(int.a, int.b) -> int {\n\treturn a + b\n}\n"
MAIN = (
    "use lib\n"
    "// add in a line comment\n"
    "/* add in a block comment */\n"
    'str.s = "add in a string"\n'
    "func.main() {\n"
    "\tint.res = add(1, 2)\n"
    "}\n"
)


def scenario_missing_wind(tmp):
    proj = Path(tmp) / "my proj"
    proj.mkdir()
    (proj / "lib.wnd").write_text(LIB)
    (proj / "main.wnd").write_text(MAIN)
    lib_uri = (proj / "lib.wnd").as_uri()
    main_uri = (proj / "main.wnd").as_uri()
    check("%20" in main_uri, "test path really needs percent-encoding")

    # No wind binary at all, and a document far bigger than a pipe buffer.
    c = Client("/nonexistent/wind-xyz", tmp)
    c.request(1, "initialize", {"rootUri": proj.as_uri(), "capabilities": {}})
    c.notify("initialized", {})
    big = MAIN + "// padding\n" * 20000
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": main_uri, "languageId": "wind", "version": 1, "text": big}})
    diags = c.wait_diagnostics(main_uri)
    check(diags == [], f"missing wind gives empty diagnostics, got {len(diags)}")
    check(c.p.poll() is None, "server survives a missing wind binary")

    # Cursor right after the last letter of add, string request id.
    col = MAIN.split("\n")[5].index("add") + 3
    r = c.request("req-1", "textDocument/definition", {
        "textDocument": {"uri": main_uri},
        "position": {"line": 5, "character": col}})
    check(r.get("id") == "req-1", f"string id echoed, got {r.get('id')!r}")
    res = r.get("result") or {}
    check(res.get("uri") == lib_uri,
          f"definition at word end jumps to encoded lib uri, got {res.get('uri')}")

    r = c.request(2, "textDocument/references", {
        "textDocument": {"uri": main_uri},
        "position": {"line": 5, "character": col - 1},
        "context": {"includeDeclaration": True}})
    check(len(r["result"]) == 2,
          f"references skip comments and strings, got {len(r['result'])}")

    r = c.request(3, "textDocument/rename", {
        "textDocument": {"uri": main_uri},
        "position": {"line": 5, "character": col - 1},
        "newName": "plus"})
    changes = (r.get("result") or {}).get("changes", {})
    total = sum(len(v) for v in changes.values())
    check(total == 2, f"rename skips comments and strings, got {total} edits")
    c.close()


def scenario_loud_wind(tmp):
    # Writes far more than a pipe buffer of diagnostics before reading
    # stdin. A server that writes the whole document first deadlocks here.
    loud = write_fake_wind(os.path.join(tmp, "loud-wind"), (
        "import sys\n"
        "for i in range(4000):\n"
        "    sys.stdout.write('{\\\"line\\\":1,\\\"column\\\":1,"
        "\\\"severity\\\":\\\"error\\\",\\\"message\\\":\\\"boom %d\\\"}\\n' % i)\n"
        "sys.stdout.flush()\n"
        "sys.stdin.read()\n"
    ))
    c = Client(loud, tmp)
    c.request(1, "initialize", {"rootUri": Path(tmp).as_uri(), "capabilities": {}})
    uri = (Path(tmp) / "big.wnd").as_uri()
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": "wind", "version": 1,
        "text": "// padding\n" * 20000}})
    diags = c.wait_diagnostics(uri)
    check(len(diags) == 4000, f"all diagnostics arrive, got {len(diags)}")
    c.close()


def scenario_many_documents(tmp):
    quiet = write_fake_wind(os.path.join(tmp, "quiet-wind"),
                            "import sys\nsys.stdin.read()\n")
    c = Client(quiet, tmp)
    c.request(1, "initialize", {"rootUri": Path(tmp).as_uri(), "capabilities": {}})
    for i in range(80):
        uri = (Path(tmp) / f"doc{i}.wnd").as_uri()
        c.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "languageId": "wind", "version": 1,
            "text": f"func.f{i}() {{ }}\n"}})
        c.wait_diagnostics(uri)
        c.notify("textDocument/didClose", {"textDocument": {"uri": uri}})
    uri = (Path(tmp) / "last.wnd").as_uri()
    text = "func.last() { }\nfunc.main() { last() }\n"
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": "wind", "version": 1, "text": text}})
    c.wait_diagnostics(uri)
    r = c.request(2, "textDocument/definition", {
        "textDocument": {"uri": uri},
        "position": {"line": 1, "character": text.split("\n")[1].index("last") + 1}})
    check((r.get("result") or {}).get("uri") == uri,
          "documents still open after 80 open/close cycles")
    c.close()


def main():
    tmp = tempfile.mkdtemp(prefix="windlsp_fake_")
    try:
        scenario_missing_wind(tmp)
        scenario_loud_wind(tmp)
        scenario_many_documents(tmp)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    if fails:
        print(f"{fails} checks failed", file=sys.stderr)
        return 1
    print("all fake-wind checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
