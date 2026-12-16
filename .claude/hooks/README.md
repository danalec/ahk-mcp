# Claude Code hooks

`validate-ahk.ps1` is a **PostToolUse** hook that validates edited AutoHotkey
files through `ahk-mcp`'s `check` engines (vanilla load-time + Rust parser).

Wire it in `.claude/settings.json` (see `../settings.example.json`):

```json
{
  "hooks": {
    "PostToolUse": [
      {
        "matcher": "Edit|Write",
        "hooks": [
          { "type": "command",
            "command": "pwsh -NoProfile -File .claude/hooks/validate-ahk.ps1" }
        ]
      }
    ]
  }
}
```

The hook reads the hook JSON from stdin, checks `tool_input.file_path`, and only
acts on `.ahk` files. It exits `2` when validation finds load-time errors (block
in fail mode) and `0` otherwise. Requires `bin\ahk-mcp.exe` (build with
`.\build.ps1`).
