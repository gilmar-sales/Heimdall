import json
import os
import queue
import subprocess
import sys
import threading
import tempfile
from pathlib import Path

server = sys.argv[1]


def frame(message):
    body = json.dumps(message, separators=(",", ":")).encode("utf-8")
    return f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body


def read_frame(stream):
    header = bytearray()
    while not header.endswith(b"\r\n\r\n"):
        value = stream.read(1)
        if not value:
            return None
        header.extend(value)
    length = int(header.decode("ascii").split(":", 1)[1].split("\r", 1)[0].strip())
    body = stream.read(length)
    return json.loads(body)


def lowercase_drive(uri):
    if os.name == "nt" and uri.startswith("file:///") and uri[8].isalpha() and uri[9:11] == ":/":
        return uri[:8] + uri[8].lower() + uri[9:]
    return uri


with tempfile.TemporaryDirectory(prefix="heimdall_lsp_project_rules_") as temporary:
    root = Path(temporary)
    (root / ".heimdall.json").write_text(json.dumps({"root": True, "rules": {
        "cpp/include-what-you-use": "warning",
        "cpp/modernize-final": "warning",
        "cpp/constant-naming": "warning",
    }, "naming": {"constants": "screaming-snake-case"}}), encoding="utf-8")
    include = root / "inc"
    include.mkdir()
    (include / "core.hpp").write_text("#pragma once\nstruct Core {};\n", encoding="utf-8")
    (include / "shape.hpp").write_text("#pragma once\nstruct Shape { virtual void draw(); };\n",
                                       encoding="utf-8")
    (include / "wrapper.hpp").write_text("#pragma once\n#include <core.hpp>\n#include <shape.hpp>\n",
                                         encoding="utf-8")
    source = root / "main.cpp"
    text = ("#include <wrapper.hpp>\n"
            "#include <shape.hpp>\n"
            "Core value;\n"
            "struct Circle : Shape { void draw() override; };\n"
            "inline constexpr std::uint32_t kNone = ~0u;\n"
            "auto value2 = kNone;\n")
    source.write_text(text, encoding="utf-8")
    usage = root / "usage.cpp"
    usage.write_text('#include "main.cpp"\nauto value3 = kNone;\n', encoding="utf-8")
    vendored = root / "vendor" / "perfetto" / "include"
    vendored.mkdir(parents=True)
    (vendored / "perfetto.h").write_text("x" * (8 * 1024 * 1024), encoding="utf-8")
    corpus = root / "bench" / "corpus"
    corpus.mkdir(parents=True)
    (corpus / "preprocessor_sample.hpp").write_text(
        "#include HEADER_NAME\nint sample;\n", encoding="utf-8")
    database = root / "compile_commands.json"
    database.write_text(json.dumps([{
        "directory": str(root),
        "command": f"c++ -I{include} -c main.cpp",
        "file": str(source),
    }]), encoding="utf-8")

    uri = lowercase_drive(source.as_uri())
    root_uri = lowercase_drive(root.as_uri())
    messages = [
        {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {
            "rootUri": root_uri,
            "capabilities": {"workspace": {"workspaceEdit": {"documentChanges": True}}},
            "initializationOptions": {"enableSemantic": True, "compileCommands": str(database),
                                      "workspaceRoot": str(root)}}},
        {"jsonrpc": "2.0", "method": "initialized", "params": {}},
        {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {
            "uri": uri, "languageId": "cpp", "version": 1, "text": text}}},
        {"jsonrpc": "2.0", "id": 2, "method": "textDocument/codeAction", "params": {
            "textDocument": {"uri": uri},
            "range": {"start": {"line": 0, "character": 0}, "end": {"line": 6, "character": 0}},
            "context": {"only": ["quickfix"], "diagnostics": [{"range": {
                "start": {"line": 4, "character": 31}, "end": {"line": 4, "character": 36}},
                "severity": 2, "code": "cpp/constant-naming", "source": "heimdall"}]} }},
        {"jsonrpc": "2.0", "id": 4, "method": "textDocument/codeAction", "params": {
            "textDocument": {"uri": uri},
            "range": {"start": {"line": 4, "character": 31}, "end": {"line": 4, "character": 36}},
            "context": {"only": ["quickfix"], "diagnostics": [{"range": {
                "start": {"line": 4, "character": 31}, "end": {"line": 4, "character": 36}},
                "severity": 2, "code": "cpp/constant-naming", "source": "heimdall"}]} }},
        {"jsonrpc": "2.0", "id": 5, "method": "textDocument/rename", "params": {
            "textDocument": {"uri": uri}, "position": {"line": 4, "character": 33},
            "newName": "NONE"}},
        {"jsonrpc": "2.0", "id": 3, "method": "shutdown", "params": {}},
        {"jsonrpc": "2.0", "method": "exit"},
    ]
    process = subprocess.Popen([server], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, cwd=root, bufsize=0)
    incoming = queue.Queue()
    def read_server_output():
        while True:
            message = read_frame(process.stdout)
            if message is None:
                return
            incoming.put(message)

    reader = threading.Thread(target=read_server_output, daemon=True)
    reader.start()
    process.stdin.write(b"".join(frame(m) for m in messages[:3]))
    process.stdin.flush()
    received = []
    while True:
        message = incoming.get(timeout=60)
        received.append(message)
        if message.get("method") == "window/logMessage" and \
                "symbol index ready" in message.get("params", {}).get("message", ""):
            break

    process.stdin.write(b"".join(frame(m) for m in messages[3:]))
    process.stdin.close()
    assert process.wait(timeout=60) == 0, process.stderr.read().decode(errors="replace")
    reader.join(timeout=5)
    while not incoming.empty():
        received.append(incoming.get())
    responses = received

    publications = [r for r in responses if r.get("method") == "textDocument/publishDiagnostics"]
    diagnostics = [d for p in publications if p["params"]["uri"] == uri for d in p["params"]["diagnostics"]]

    iwyu = [d for d in diagnostics if d["code"] == "cpp/include-what-you-use"]
    assert len(iwyu) == 1, diagnostics
    assert "core.hpp" in iwyu[0]["message"], iwyu
    assert iwyu[0]["range"]["start"]["line"] == 2, iwyu

    final = [d for d in diagnostics if d["code"] == "cpp/modernize-final"]
    assert len(final) == 1, diagnostics
    assert "Circle" in final[0]["message"], final
    assert final[0]["range"]["start"]["line"] == 3, final

    constant = [d for d in diagnostics if d["code"] == "cpp/constant-naming"]
    assert len(constant) == 1, diagnostics
    assert "SCREAMING_SNAKE_CASE" in constant[0]["message"], constant
    assert constant[0]["range"]["start"]["line"] == 4, constant

    actions = next(r for r in responses if r.get("id") == 2)["result"]
    add_include = [a for a in actions if "#include <core.hpp>" in a["title"]]
    assert len(add_include) == 1, actions
    assert add_include[0]["kind"] == "quickfix"
    assert not add_include[0].get("isPreferred"), add_include
    edit = next(iter(add_include[0]["edit"]["changes"].values()))[0]
    assert edit["newText"] == ("#include <core.hpp>\n"
                               "#include <shape.hpp>\n"
                               "#include <wrapper.hpp>\n"), edit
    assert edit["range"]["start"] == {"line": 0, "character": 0}, edit
    assert edit["range"]["end"] == {"line": 2, "character": 0}, edit

    mark_final = [a for a in actions if "final" in a["title"]]
    assert len(mark_final) == 1, actions
    assert not mark_final[0].get("isPreferred"), mark_final
    edit = next(iter(mark_final[0]["edit"]["changes"].values()))[0]
    assert edit["newText"] == " final", edit

    rename_constant = [a for a in actions if a["title"] == "Rename constant to NONE"]
    assert len(rename_constant) == 1, (actions, next(r for r in responses if r.get("id") == 5))
    assert rename_constant[0]["kind"] == "quickfix", rename_constant
    assert not rename_constant[0].get("isPreferred"), rename_constant
    assert rename_constant[0]["command"]["command"] == "heimdall.renameConstant"
    assert rename_constant[0]["command"]["arguments"] == [
        uri, {"line": 4, "character": 31}, "NONE"]

    focused_actions = next(r for r in responses if r.get("id") == 4)["result"]
    focused_rename = [a for a in focused_actions if a["title"] == "Rename constant to NONE"]
    assert len(focused_rename) == 1, focused_actions
    assert focused_rename[0]["command"]["command"] == "heimdall.renameConstant"

    lsp_rename = next(r for r in responses if r.get("id") == 5)
    assert "error" not in lsp_rename, lsp_rename
    lsp_edits = [edit for change in lsp_rename["result"]["documentChanges"]
                 for edit in change["edits"]]
    assert len(lsp_edits) == 3, lsp_rename
    assert [edit["newText"] for edit in lsp_edits] == ["NONE", "NONE", "NONE"], lsp_rename
