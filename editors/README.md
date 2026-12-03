# Editor support

`oby --lsp` is a language server: one binary, LSP over stdio, no runtime, no
daemon, no network. Any LSP-capable editor can use it — build it with
`bash compile.sh`, and the server is `build/oby --lsp`. The client's language
id is `oby` for `*.oby` files. (`editors/nvim/` holds Neovim syntax files and
an install script for them; `editors/vscode/` is a dependency-free client
extension.)

| Feature | Method | Notes |
|---|---|---|
| Live diagnostics | `textDocument/publishDiagnostics` | On open, on every change; cleared on close |
| Hover | `textDocument/hover` | The resolved type; a function shows its declaration with the parameters named (`(int a) -> int`), as a fenced markdown block |
| Go to definition | `textDocument/definition` | Declarations in this file or an import; the embedded prelude has no file to jump to |
| Completion | `textDocument/completion` | Members after `.`, statics and enum constants after `::` (qualified names too, `Input::Key::`), names elsewhere |
| Document symbols | `textDocument/documentSymbol` | Outline: types, functions, globals; members and enum constants as children |
| Semantic tokens | `textDocument/semanticTokens/full` | Whole-file, identifiers only: declarations, references and members, with `declaration`, `static` and `defaultLibrary` |

What the client needs to know:

* **Full sync**: `textDocumentSync: 1` — send the whole buffer on each change;
  there is nothing incremental to configure.
* **Position encoding** is negotiated (UTF-16 unless the client offers
  `utf-8`); nothing to set on either side.
* **Diagnostics cover the imports too.** A check publishes the open document's
  diagnostics and each `use`d file's against its own URI, so an error in an
  import shows up without opening it. An import that is itself open is left to
  its own check, and the embedded prelude is skipped — it has no file to open.
* **Imports are read as they are being edited, not as they were last saved.**
  A `use`d path that the client has open is read from its buffer (an open file
  that was never saved resolves too), and a change to it re-checks the
  documents that read it — transitively — so an importer's diagnostics follow
  its imports without a save.
* **Definition can leave the file**: it jumps into an import, and into the
  prelude when the server was started with `OBY_PRELUDE_SOURCE` set (see
  `editors/zed/README.md`).
* **Completion works while typing**: `.` and `::` complete members and statics,
  and the text on the line does not have to parse.
* **Semantic tokens are identifiers only** — the names the checker resolved.
  Keywords, strings, numbers, comments and punctuation stay the grammar's job,
  so a client should layer the tokens over syntax highlighting rather than
  replace it with them: in Zed that is `"semantic_tokens": "combined"` (off
  by default there; see `editors/zed/README.md`).

Not there yet: formatting, rename, find references, workspace symbols.

## Check it by hand

```sh
send() { printf 'Content-Length: %d\r\n\r\n%s' "${#1}" "$1"; }
{
  send '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"capabilities":{}}}'
  send '{"jsonrpc":"2.0","id":2,"method":"shutdown"}'
  send '{"jsonrpc":"2.0","method":"exit"}'
} | ./build/oby --lsp
```

Two framed responses (`initialize`, `shutdown`) and an exit status of 0 mean
the binary is ready; point an editor at the same command.

## Neovim (built-in LSP)

```lua
vim.filetype.add({ extension = { oby = "oby" } })

vim.api.nvim_create_autocmd("FileType", {
  pattern = "oby",
  callback = function()
    vim.lsp.start({
      name = "oby",
      cmd = { "oby", "--lsp" }, -- or an absolute path to the binary
      root_dir = vim.fs.dirname(vim.api.nvim_buf_get_name(0)),
    })
  end,
})
```

Plus the syntax file: `bash editors/nvim/install_oby_syntax.sh` (or copy
`editors/nvim/syntax/oby.vim` and `editors/nvim/ftdetect/oby.vim` into your
config by hand).

## Helix

In `~/.config/helix/languages.toml`:

```toml
[language-server.oby]
command = "oby"
args = ["--lsp"]

[[language]]
name = "oby"
file-types = ["oby"]
comment-token = "//"
indent = { tab-width = 4, unit = "\t" }
language-servers = ["oby"]
```

Highlighting needs a tree-sitter grammar: one now exists in
`editors/tree-sitter-oby/`, and Helix will pick it up once it is published
somewhere it can fetch from. The language server works either way.

## Emacs (eglot)

```elisp
(with-eval-after-load 'eglot
  (add-to-list 'eglot-server-programs '(prog-mode . ("oby" "--lsp"))))
(add-to-list 'auto-mode-alist '("\\.oby\\'" . prog-mode))
```

Then `M-x eglot` in an `oby` buffer.

## VS Code

`editors/vscode/` is the client extension: dependency-free, no build step,
installed by copying it into VS Code's extensions directory. Its README covers
the two settings (`oby.languageServer.path` and `.arguments`), the
Remote - WSL shape (the extension runs where the files are, so the binary path
is the Linux one there), and `node editors/vscode/smoke-test.js`, which drives
the extension against a real `oby --lsp` and checks each feature.

## Others

Zed needs no client extension of ours: the server *command* lives in settings
(`lsp.oby.binary`), so only the name registration needs one, and the addon's
stub wasm is it. `editors/zed/README.md` lays out the routes, the semantic
token styling, and what a remote project changes.

Highlighting is the tree-sitter grammar in `editors/tree-sitter-oby/`. It is
wired into Zed, which reaches it inside this repository through the extension's
`path` field. Helix and Neovim fetch a grammar by repository instead, so they
would need the grammar as a repository of its own — a copy of that directory
with the grammar at its root. Until then they get the language server only.

## The server in WSL

`oby` builds and runs in Linux. When the editor is a Windows program and the
server is the WSL binary, launch it through `wsl.exe`:

```
wsl.exe -e /mnt/c/Users/user/oby/build/oby --lsp
```

(`wsl.exe -e` runs the Linux binary directly, no shell involved.) For Neovim
on Windows the same command goes in `cmd`:

```lua
cmd = { "wsl.exe", "-e", "/mnt/c/Users/user/oby/build/oby", "--lsp" },
```

Paths: a Windows client sends Windows paths (`file:///c%3A/...`), which decode
to `/c:/...` on the WSL side. The server prefers the `/mnt/c/...` spelling when
that is where the document's directory actually is, so `use` imports resolve
normally — and a URI it hands back (a definition, an import's diagnostics) is
spelled the way the client spells it, `file:///c%3A/...` again.
