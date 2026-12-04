# Heimdall for OpenIDEA

C++ linting, formatting, and `heimdall-lsp` integration for [OpenIDEA](https://github.com/l0ng-ai/openidea).

## Features

1. **Plugin Formatter (`c`, `cpp`, `objective-c`, `objective-cpp`)**
   - Integrates with OpenIDEA's **Format Document**, **Format Selection**, and **Format on Save** via `heimdall format --stdin --assume-filename <path>`.
   - Respects your workspace `.heimdall.json` configuration.
   - Select **Heimdall - C++ Lint and Format** under **Settings › Editor › Code Style › Formatter › Plugin Formatters**.

2. **LSP Integration (`heimdall-lsp`)**
   - Run **Heimdall: Use heimdall-lsp in This Project** (from Search Everywhere or **Tools**) to configure `.openidea/settings.toml`:
     ```toml
     [languageServers.clangd]
     command = "heimdall-lsp"
     args = []
     ```
   - You can customize the executable path under **Settings › Plugins › Heimdall › Language Server Command**.

3. **Config & On-Demand / On-Save Linting**
   - **Heimdall: Initialize Config File (.heimdall.json)** runs `heimdall init` in the project root.
   - **Heimdall: Lint Current File** runs `heimdall lint --json` on the active C/C++ file and publishes diagnostics to the Problems view.
   - Optional **Lint on Save (CLI)** setting for users who keep `clangd` as their LSP and only want Heimdall's linter on save.

## Building & Installing Locally

Requires Rust with the `wasm32-wasip2` target and `heimdall` / `heimdall-lsp` on your `PATH` (or configured in settings):

```sh
rustup target add wasm32-wasip2
cargo test
cargo build --release --target wasm32-wasip2
```

If using the `openidea-plugin` CLI:

```sh
cargo install --locked --git https://github.com/l0ng-ai/openidea ide-host --bin openidea-plugin
openidea-plugin build
openidea-plugin link
```

## Publishing to `l0ng-ai/openidea-plugins`

1. Generate a publisher key once: `openidea-plugin keygen publisher.key`
2. Pack & sign: `openidea-plugin pack . --key publisher.key --publisher gilmar-sales`
3. Attach the `.oiplugin` artifact to a GitHub release and open a PR to [`l0ng-ai/openidea-plugins`](https://github.com/l0ng-ai/openidea-plugins).
