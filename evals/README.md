# ahk-mcp Evals

Assertion-based functional evals across the MCP tools (parity with TrueCrime's
eval harness). The corpus is [`mcp-evals.json`](mcp-evals.json); the grader is
[`../test/test_evals.py`](../test/test_evals.py) (also wired as Gate 30 in the
regression suite).

Run:

```powershell
python -I test\test_evals.py
```

Each eval names a `tool`, an `input` object, and `assertions`:

- `contains` / `not_contains` — substring checks on the raw result text.
- `path_equals` — a dot-path into the parsed JSON result must equal `value`.

The grader spawns `bin\ahk-mcp.exe`, runs each tool, evaluates the assertions,
and exits non-zero on any failure. Add cases to `mcp-evals.json` to extend
coverage; no code change is needed.
