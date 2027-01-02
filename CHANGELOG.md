# Changelog

## Unreleased

- Document and range formatting, document highlight, folding ranges
  and semantic tokens.
- Code actions with quick fixes for common compiler diagnostics, plus
  a format document action.
- Rename, references and highlight follow scopes: locals, parameters,
  shadowing and nested blocks. Rename can be prepared first.
- Installed wndpkg packages from `wind.lock` are indexed from the
  store, native function lists included. Rename skips package files.
- Examples in plain Wind under `examples`.
- Checked against Wind 4.1.0. Diagnostics from the compiler now cover
  the new error for arguments passed to JSON value methods, and CI runs
  the end-to-end test with the Wind 4.1.0 binary.

## 0.1.1

- The server no longer dies when the `wind` binary is missing from `PATH`.
- Diagnostics no longer deadlock on large documents. The document is
  written while compiler output is drained.
- References and rename skip comments and string literals.
- Definition and hover work with the cursor right after an identifier.
- File URIs are percent-encoded and decoded, so folders with spaces work.
- String request ids are echoed back as strings.
- Closed documents free their slot, so more than 64 files can be opened
  over a session.
