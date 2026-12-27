# vLang for VS Code

Highlighting for vLang (`.vl`) and the Vitra Shader Language (`.vsl`), snippets, formatting with `vlangfmt`, and everything `vlangc lsp` offers: diagnostics as you type, hover, go to definition, document symbols, completion (module, value and enum members, locals in scope, keywords, with signatures and doc comments) and signature help. Completion keeps working in code that does not parse yet, such as `net.` in a function whose braces are not closed.

## Install

```sh
./install.sh
```

This packages the folder with its runtime dependencies as `vlang-<version>.vsix` and installs it with `code --install-extension` (the `code` command must be on `PATH`). Run it again after pulling changes, then reload the VS Code window. If `vlangc` is not on `PATH`, set `vlang.compilerPath`.

## Settings

| Setting | Default | |
|---|---|---|
| `vlang.compilerPath` | `vlangc` | The compiler; the server runs as `vlangc lsp` |
| `vlang.formatterPath` | (next to vlangc) | `vlangfmt` |
| `vlang.includePaths` | `[]` | Extra `-I` module directories; workspace folders are always included |
| `vlang.trace.server` | `off` | Log LSP traffic to the vLang output channel |

## Commands

*vLang: Run Current File* (also the run button in the editor title), *vLang: Test Current File*, *vLang: Restart Language Server*.

## Development

`syntaxes/*.tmLanguage.json` are generated: edit `syntaxes/gen.py` and run `python3 syntaxes/gen.py`. Keep its keyword lists in step with `editors/vim/syntax` and `src/lexer.l`. `npm install && npm test` tokenizes every program in `../../test` and checks a few scopes, then loads the extension against a stand-in for the VS Code API.
