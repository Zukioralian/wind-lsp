# Changelog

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
