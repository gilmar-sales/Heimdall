//! Heimdall extension for OpenIDEA:
//! - Registers as a Plugin Formatter (`c`, `cpp`, `objective-c`, `objective-cpp`)
//!   using `heimdall format --stdin --assume-filename <path>`.
//! - Provides commands to configure `heimdall-lsp` in `.openidea/settings.toml`,
//!   initialize `.heimdall.json` via `heimdall init`, and lint files via `heimdall lint --json`.

use openidea_plugin::host;
use openidea_plugin::language_features::{Document, FormatOptions, LanguageFeatures};
use openidea_plugin::{
    Diagnostic, Error, Event, EventKind, Invocation, NotificationLevel, Plugin, Position, Project, Range, Severity,
    TextEdit, register_plugin,
};
use serde::Deserialize;

const CPP_EXTENSIONS: &[&str] = &[
    "c", "cc", "cpp", "cxx", "c++", "h", "hh", "hpp", "hxx", "h++", "inl", "ipp", "tpp", "cppm", "ixx", "mpp", "ccm",
    "cxxm", "m", "mm",
];

#[derive(Default)]
pub struct HeimdallPlugin;

#[derive(Deserialize)]
struct LintFileReport {
    #[serde(default)]
    diagnostics: Vec<HeimdallJsonDiagnostic>,
}

#[derive(Deserialize)]
struct HeimdallJsonDiagnostic {
    line: u32,
    column: u32,
    severity: String,
    #[serde(default)]
    code: String,
    message: String,
}

fn is_cpp_path(path: &str) -> bool {
    let ext = path.rsplit('.').next().unwrap_or("");
    !ext.is_empty() && CPP_EXTENSIONS.iter().any(|candidate| candidate.eq_ignore_ascii_case(ext))
}

fn utf16_end_position(text: &str) -> Position {
    let mut line = 0u32;
    let mut last_line_start = 0usize;
    for (idx, ch) in text.char_indices() {
        if ch == '\n' {
            line += 1;
            last_line_start = idx + 1;
        }
    }
    let character = text[last_line_start..].encode_utf16().count() as u32;
    Position::new(line, character)
}

fn escape_toml_basic_string(value: &str) -> String {
    value.replace('\\', "\\\\").replace('"', "\\\"")
}

/// Inserts or updates `[languageServers.clangd]` in `.openidea/settings.toml`
/// so OpenIDEA launches `heimdall-lsp` for C, C++, Objective-C, and Objective-C++.
pub fn upsert_lsp_settings(existing: &str, lsp_command: &str) -> String {
    let escaped = escape_toml_basic_string(lsp_command);
    let replacement_block = format!("[languageServers.clangd]\ncommand = \"{escaped}\"\nargs = []\n");

    let mut out = String::new();
    let mut in_clangd_section = false;
    let mut replaced = false;

    for line in existing.split_inclusive('\n') {
        let trimmed = line.trim();
        if trimmed.starts_with('[') && trimmed.ends_with(']') {
            if trimmed == "[languageServers.clangd]" {
                in_clangd_section = true;
                if !replaced {
                    out.push_str(&replacement_block);
                    replaced = true;
                }
                continue;
            }
            in_clangd_section = false;
        }
        if !in_clangd_section {
            out.push_str(line);
        }
    }

    if !replaced {
        if !out.is_empty() && !out.ends_with('\n') {
            out.push('\n');
        }
        if !out.is_empty() && !out.ends_with("\n\n") {
            out.push('\n');
        }
        out.push_str(&replacement_block);
    }

    out
}

/// Parses `heimdall lint --json` stdout into OpenIDEA diagnostics.
pub fn parse_lint_diagnostics(json: &str) -> Vec<Diagnostic> {
    let Ok(report) = serde_json::from_str::<LintFileReport>(json) else {
        return Vec::new();
    };
    report
        .diagnostics
        .into_iter()
        .map(|item| {
            let line = item.line.saturating_sub(1);
            let col = item.column.saturating_sub(1);
            let pos = Position::new(line, col);
            let range = Range::new(pos, Position::new(line, col + 1));
            let severity = match item.severity.as_str() {
                "error" => Severity::Error,
                "info" => Severity::Info,
                "hint" => Severity::Hint,
                _ => Severity::Warning,
            };
            let mut diag = Diagnostic::new(range, severity, item.message);
            diag.source = Some("heimdall".to_owned());
            if !item.code.is_empty() {
                diag = diag.code(item.code);
            }
            diag
        })
        .collect()
}

fn resolve_project(path: Option<&str>, ctx: Option<&Invocation>) -> Result<Project, Error> {
    if let Some(p) = path.and_then(host::project_of) {
        return Ok(p);
    }
    if let Some(p) = ctx.and_then(Invocation::project) {
        return Ok(p);
    }
    host::projects()?
        .into_iter()
        .next()
        .ok_or_else(|| Error::NotFound("no open project".to_owned()))
}

fn non_empty_setting(key: &str) -> Option<String> {
    host::setting_string(key).map(|v| v.trim().to_owned()).filter(|v| !v.is_empty())
}

fn lint_file(path: &str, ctx: Option<&Invocation>) -> Result<usize, Error> {
    let project = resolve_project(Some(path), ctx)?;
    let mut args = vec!["lint".to_owned(), "--json".to_owned()];
    if let Some(config) = non_empty_setting("configPath") {
        args.push("--config".to_owned());
        args.push(config);
    }
    if host::setting_bool("enableSemantic").unwrap_or(false) {
        let compile_commands = non_empty_setting("compileCommands")
            .unwrap_or_else(|| "build/compile_commands.json".to_owned());
        args.push("--semantic".to_owned());
        args.push("--compile-commands".to_owned());
        args.push(compile_commands);
    }
    args.push(path.to_owned());

    let out = project.run_process("heimdall", &args, None)?;
    if out.stdout.trim().is_empty() && out.status != Some(0) {
        let msg = if out.stderr.trim().is_empty() {
            format!("heimdall lint exited with status {:?}", out.status)
        } else {
            out.stderr.trim().to_owned()
        };
        return Err(Error::Failed(msg));
    }

    let diagnostics = parse_lint_diagnostics(&out.stdout);
    let count = diagnostics.len();
    host::publish_diagnostics(path, &diagnostics)?;
    Ok(count)
}

impl LanguageFeatures for HeimdallPlugin {
    fn format(
        &mut self,
        doc: &Document,
        _range: Option<Range>,
        _options: FormatOptions,
    ) -> Result<Vec<TextEdit>, Error> {
        let mut args = vec![
            "format".to_owned(),
            "--stdin".to_owned(),
            "--assume-filename".to_owned(),
            doc.path.clone(),
        ];
        if let Some(config) = non_empty_setting("configPath") {
            args.push("--config".to_owned());
            args.push(config);
        }

        let out = if let Some(project) = host::project_of(&doc.path) {
            project.run_process("heimdall", &args, Some(&doc.text))?
        } else {
            host::run_process("heimdall", &args, Some(&doc.text))?
        };

        if out.status != Some(0) {
            let msg = if out.stderr.trim().is_empty() {
                format!("heimdall format failed with status {:?}", out.status)
            } else {
                out.stderr.trim().to_owned()
            };
            return Err(Error::Failed(msg));
        }

        if out.stdout == doc.text {
            return Ok(Vec::new());
        }

        Ok(vec![TextEdit {
            range: Range::new(Position::new(0, 0), utf16_end_position(&doc.text)),
            text: out.stdout,
        }])
    }
}

impl Plugin for HeimdallPlugin {
    fn activate(&mut self, _ctx: &openidea_plugin::Context) -> Result<(), Error> {
        match host::subscribe(EventKind::FileSaved) {
            Ok(()) | Err(Error::Denied(_)) => Ok(()),
            Err(err) => Err(err),
        }
    }

    fn run_command(&mut self, id: &str, ctx: &Invocation, _arg: Option<&str>) -> Result<Option<String>, Error> {
        match id {
            "configure-lsp" => {
                let project = resolve_project(None, Some(ctx))?;
                let lsp_command = non_empty_setting("lspCommand").unwrap_or_else(|| "heimdall-lsp".to_owned());
                let existing = match project.read_file(".openidea/settings.toml") {
                    Ok(content) => content,
                    Err(Error::NotFound(_)) => String::new(),
                    Err(err) => return Err(err),
                };
                let updated = upsert_lsp_settings(&existing, &lsp_command);
                project.write_file(".openidea/settings.toml", &updated)?;
                let message = format!(
                    "Configured .openidea/settings.toml to use `{lsp_command}`. Restart or reload the C/C++ language server to apply."
                );
                host::notify(NotificationLevel::Info, "Heimdall", &message);
                Ok(Some(message))
            }
            "init-config" => {
                let project = resolve_project(None, Some(ctx))?;
                let root = project.root()?;
                let args = vec!["init".to_owned(), root];
                let out = project.run_process("heimdall", &args, None)?;
                if out.status != Some(0) {
                    let msg = if out.stderr.trim().is_empty() {
                        format!("heimdall init failed with status {:?}", out.status)
                    } else {
                        out.stderr.trim().to_owned()
                    };
                    return Err(Error::Failed(msg));
                }
                let message = out.stdout.trim().to_owned();
                let summary = if message.is_empty() {
                    "Created .heimdall.json".to_owned()
                } else {
                    message
                };
                host::notify(NotificationLevel::Info, "Heimdall", &summary);
                Ok(Some(summary))
            }
            "lint-file" => {
                let editor = ctx
                    .editor()
                    .ok_or_else(|| Error::Invalid("open a C/C++ file before running Heimdall lint".to_owned()))?;
                let path = editor.path();
                if !is_cpp_path(&path) {
                    return Err(Error::Invalid(format!("{path} is not a supported C/C++ file")));
                }
                let count = lint_file(&path, Some(ctx))?;
                Ok(Some(format!("Heimdall reported {count} diagnostic(s) in {path}")))
            }
            other => Err(Error::NotFound(format!("unknown command: {other}"))),
        }
    }

    fn handle_events(&mut self, events: &[Event], ctx: &Invocation) {
        if !host::setting_bool("lintOnSave").unwrap_or(false) {
            return;
        }
        for event in events {
            if let Event::FileSaved(path) = event
                && is_cpp_path(path)
            {
                let _ = lint_file(path, Some(ctx));
            }
        }
    }
}

register_plugin!(HeimdallPlugin, language_features);

#[cfg(test)]
mod tests {
    use super::*;
    use openidea_plugin::ProcessOutput;
    use openidea_plugin::mock::MockHost;

    #[test]
    fn format_returns_full_document_edit_when_changed() {
        let host = MockHost::install().with_capabilities(&["project.read", "process:heimdall"]);
        host.set_project_root(Some("/project"));
        host.on_process("heimdall", |args, stdin| {
            assert_eq!(args, &["format", "--stdin", "--assume-filename", "/project/main.cpp"]);
            assert_eq!(stdin.as_deref(), Some("int main(){return 0;}"));
            Ok(ProcessOutput {
                status: Some(0),
                stdout: "int main()\n{\n\treturn 0;\n}\n".to_owned(),
                stderr: String::new(),
            })
        });

        let doc = Document {
            path: "/project/main.cpp".to_owned(),
            language: "cpp".to_owned(),
            version: 1,
            text: "int main(){return 0;}".to_owned(),
        };
        let edits = HeimdallPlugin
            .format(&doc, None, FormatOptions { tab_size: 4, insert_spaces: false })
            .expect("format succeeds");

        assert_eq!(edits.len(), 1);
        assert_eq!(edits[0].range, Range::new(Position::new(0, 0), Position::new(0, 21)));
        assert_eq!(edits[0].text, "int main()\n{\n\treturn 0;\n}\n");
    }

    #[test]
    fn format_returns_empty_edits_when_already_formatted() {
        let host = MockHost::install().with_capabilities(&["project.read", "process:heimdall"]);
        host.set_project_root(Some("/project"));
        host.on_process("heimdall", |_, stdin| {
            Ok(ProcessOutput {
                status: Some(0),
                stdout: stdin.unwrap_or_default().to_string(),
                stderr: String::new(),
            })
        });

        let doc = Document {
            path: "/project/main.cpp".to_owned(),
            language: "cpp".to_owned(),
            version: 1,
            text: "int main()\n{\n\treturn 0;\n}\n".to_owned(),
        };
        let edits = HeimdallPlugin
            .format(&doc, None, FormatOptions { tab_size: 4, insert_spaces: false })
            .expect("format succeeds");

        assert!(edits.is_empty());
    }

    #[test]
    fn upsert_lsp_settings_preserves_other_sections_and_replaces_clangd() {
        let existing = "[languages.cpp]\nstandard = \"c++20\"\n\n[languageServers.clangd]\ncommand = \"clangd\"\nargs = [\"--background-index\"]\n\n[editor]\ntabSize = 4\n";
        let updated = upsert_lsp_settings(existing, "C:\\tools\\heimdall-lsp.exe");

        assert!(updated.contains("[languages.cpp]\nstandard = \"c++20\""));
        assert!(updated.contains("[languageServers.clangd]\ncommand = \"C:\\\\tools\\\\heimdall-lsp.exe\"\nargs = []\n"));
        assert!(updated.contains("[editor]\ntabSize = 4"));
        assert!(!updated.contains("--background-index"));
    }

    #[test]
    fn configure_lsp_writes_project_settings_toml() {
        let host = MockHost::install().with_capabilities(&["project.read", "project.write"]);
        host.set_project_root(Some("/project"));

        let result = HeimdallPlugin
            .run_command("configure-lsp", &host.invocation(), None)
            .expect("configure-lsp succeeds");
        assert!(result.is_some());

        let written = host
            .invocation()
            .project()
            .expect("project")
            .read_file(".openidea/settings.toml")
            .expect("settings.toml written");
        assert!(written.contains("[languageServers.clangd]"));
        assert!(written.contains("command = \"heimdall-lsp\""));
    }

    #[test]
    fn parses_heimdall_json_diagnostics() {
        let json = r#"{"diagnostics":[{"file":"a.cpp","line":3,"column":5,"severity":"warning","code":"readability/magic-numbers","message":"avoid magic number"}]}"#;
        let diags = parse_lint_diagnostics(json);
        assert_eq!(diags.len(), 1);
        assert_eq!(diags[0].range, Range::new(Position::new(2, 4), Position::new(2, 5)));
        assert_eq!(diags[0].severity, Severity::Warning);
        assert_eq!(diags[0].code.as_deref(), Some("readability/magic-numbers"));
        assert_eq!(diags[0].source.as_deref(), Some("heimdall"));
    }
}
