[Русский](README.md)

# wind-lsp

A language server for Wind 4.0.0. Written in C, talks to the editor over LSP.

## Dependencies

- `gcc` or `clang`, `make`
- `wind` 4.0.0 in `PATH`, or at the path given as the server's first argument
- Python 3 for the tests

## Build and run

```sh
make
./wind-lsp ../bin/wind
```

## Features

- Checks the open buffer with `wind check --stdin --diag-json` on open, change and save. The editor gets the error code and range from the compiler. If the range has no end, the server highlights the name or a single character.
- Completion for keywords, types, functions and global variables (`completion`). After `thread.` the server offers `spawn(`, `channel(` and other calls without repeating `thread.`.
- Go to definition across the whole project, not just the open file (`definition`)
- Find references (`references`) and rename across every file in the workspace (`rename`)
- Hover shows a function signature, or a variable or type declaration (`hover`)
- Parameter hints while calling a function (`signatureHelp`, on `(` and `,`)
- Symbols in the file (`documentSymbol`) and symbol search across the project (`workspace/symbol`)
- Columns are converted from UTF-8 bytes to UTF-16 units, so Cyrillic and emoji do not shift error highlights.

## Threads in Hosted

```wind
worker func.double(int.x) -> int { return x + x }
var job = thread.spawn(double, 21)
console.print(job.join())
```

Hover over `double` and the signature shows `worker`. A second `job.join()` call in this example raises error `W2004`. After `job.` the server offers thread handle methods and methods of other objects, with no type check. The compiler does the checking.

## Project index

On `initialize` the server takes `rootUri` or `rootPath` and looks for `.wnd` files in the project's subfolders. Functions, `struct`, `class` and `interface` declarations and global variables go into the index, including `global var` and `global Channel<unique<int.list>>.messages`. Hidden folders, `node_modules`, `target` and `build` are skipped. Limits: 256 files and 4096 declarations.

For open files the server reads the text from the editor. References and rename see unsaved edits, but names are compared without scope or overload resolution. Check the edit list before renaming. Declarations from packages outside the workspace are not read.

## Tests

`make test` builds the server and runs `tests/test_lsp.py`. The tests create a temporary project, send JSON-RPC requests and check the answers, including Wind 4.0.0 error ranges and thread hints. By default the tests call `../bin/wind`. To test the compiler from `PATH`, run `make test WIND=wind`.

## Editor setup

- **Kate / KWrite**: copy `editors/kate/wind.xml` to `~/.local/share/org.kde.syntax-highlighting/syntax/` and configure `wind-lsp` in `~/.config/kate/lspclient/settings.json`.
- **VS Code**: copy `editors/vscode` to `~/.vscode/extensions/wind-lang` and run `npm install --omit=dev` there. Add `wind-lsp` and `wind` to `PATH` and restart the editor.

> [!NOTE]
> Experimental project. It may not work reliably.
