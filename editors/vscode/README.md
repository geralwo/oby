# VS Code

VS Code has no way to attach a language server to a language it does not know,
so it needs a client extension, and this is one. It is plain JavaScript with no
dependencies and no build step, because `oby --lsp` implements a small slice of
the protocol and this speaks exactly that: diagnostics, hover, go to definition,
completion, the outline, and semantic tokens.

There is no TextMate grammar yet, so the base colouring is VS Code's plain
text: keywords, strings, numbers, comments and punctuation render uncoloured,
and the identifiers the server resolved take the theme's semantic-token
colours. `plans/issues/editor-tooling/08-textmate-grammar.md` tracks the gap.

## Install

Copy (or symlink) this directory into VS Code's extensions directory, under a
versioned name:

| OS | directory |
| -- | --------- |
| Windows | `%USERPROFILE%\.vscode\extensions\` |
| Linux/macOS | `~/.vscode/extensions/` |

```sh
cp -r editors/vscode "$HOME/.vscode/extensions/oby-0.1.0"
```

Reload the window, then open any `.oby` file. In a Remote - WSL (or SSH) window
the extension runs where the files are, so it has to be installed on that side
too. `vsce package` makes an installable VSIX if you prefer one, but that needs
npm; this extension itself does not.

## Settings

| setting | default | |
| ------- | ------- | - |
| `oby.languageServer.path` | `oby` | the binary, or a launcher for it |
| `oby.languageServer.arguments` | `["--lsp"]` | |

For a build inside WSL while VS Code runs on Windows:

```json
"oby.languageServer.path": "wsl.exe",
"oby.languageServer.arguments": ["-e", "/mnt/c/Users/user/oby/build/oby", "--lsp"]
```

Under Remote - WSL, or on a Linux build, it is the Linux path with no wrapper —
the same shape Zed's remote settings take (`editors/zed/README.md`). A remote
window runs the extension on the host that holds the files, so that is also
where the setting belongs: VS Code keeps machine-specific settings in
`~/.vscode-server/data/Machine/settings.json` on the Linux host, the
counterpart of what Zed calls the server settings. Without it the extension
falls back to `oby` on the host's `PATH`, which is what "cannot run `oby`:
spawn oby ENOENT" means.

Changing either setting restarts the server; a rebuilt binary is picked up the
same way.

## Check it

```sh
node editors/vscode/smoke-test.js            # bash compile.sh first; or pass a path to a binary
```

runs the extension against a real `oby --lsp` through a stub of the VS Code
API: it opens a document, then checks diagnostics (on open and after a change),
hover, definition, completion, the symbol outline and semantic tokens, one
line per check.