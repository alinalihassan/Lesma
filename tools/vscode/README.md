# Lesma VS Code Extension

This directory contains the VS Code extension for Lesma inside the main
compiler repository.

## Features

- Syntax highlighting for `.les`
- Language configuration for auto-close and indent/dedent behavior
- Native LSP integration via `lesma lsp`
- Document formatting for `.les` via `lesma lsp`
- Commands for installing Lesma and running the active file

## Native language server

The extension launches `lesma lsp` over stdio: the language server is part of
the compiler. Set `lesma.compilerPath` to your `lesma` executable if it is not
on your `PATH`.

The extension registers as the document formatter for `.les` files through the
language server's standard `textDocument/formatting` support. This makes
**Format Document** work in VS Code without temp-file CLI wrapping.

If you want automatic formatting on save, use the standard VS Code setting:

- global: `"editor.formatOnSave": true`
- Lesma-only: `"[lesma]": { "editor.formatOnSave": true }`

Language features only apply to `.les` files. For C++ development in the
compiler itself, use `clangd` or another C++ extension.

## Building

Run all commands from `tools/vscode`:

- `npm install`
- `npm run compile`
- `npm run lint`

For local development in VS Code:

1. Open the repository root in VS Code (the launch configurations are in its `.vscode/launch.json`).
2. Launch the `Lesma: Run Extension` debug configuration (`Lesma: Run Extension (watch)` rebuilds
   as you edit).
3. Open a `.les` file in the Extension Development Host.

## Troubleshooting

Open `Output -> Lesma Language Server` in VS Code. A healthy startup logs
`lesma lsp connected` after the server launches.
