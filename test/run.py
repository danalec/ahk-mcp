"""Master regression suite runner for ahk-mcp."""
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

SUITES = [
    ("Gate 1: MCP Protocol & Routing", "test_protocol.py"),
    ("Gate 1: Desktop Isolation & IAT Shield", "test_desktop_isolation.py"),
    ("Gate 2/4: Debugger, Inspect, Eval & Attach", "test_debugger.py"),
    ("Gate 3: Tracer, Profiler & Fast Breakpoints", "test_tracer_profiler.py"),
    ("Gate 3: Corpus Parity vs ahk-headless", "test_corpus_parity.py"),
    ("Gate 5: VEH Crash, DR0 Watchpoints, Win32 & Diff", "test_advanced.py"),
    ("Gate 6: Optional GhydraMCP Integration", "test_ghydra.py"),
    ("Gate 7: Win32 Enter+Exit, Call Graph, Memory & Rust Bridge", "test_insights.py"),
    ("Gate 8: User Oracle Paths, Config JSON & SHA-256 Overrides", "test_oracle_config.py"),
    ("Gate 9: Upstream MCP Aggregation (stdio, TCP, Streamable HTTP)", "test_upstream.py"),
    ("Gate 10: Progressive Tool Discovery & Tool RAG", "test_tool_rag.py"),
    ("Gate 11: Ephemeral Artifact Store & Session RAG", "test_artifacts.py"),
    ("Gate 12: Declarative DAG Executor & Presets", "test_dag.py"),
    ("Gate 13: Security 3-Lite (Elastic RAM, Env Sanitize, Low Integrity, Lock Config)", "test_security_3lite.py"),
    ("Gate 14: Memory-Only GUI & Zero-Popup Debugging (gui_render)", "test_headless_gui.py"),
    ("Gate 15: Oracle Downloader, Zip Safety & Auto-Discovery", "test_fetch_oracles.py"),
    ("Gate 16: KeyHistory Debugger, Hook Virtualization & KeyManager", "test_key_history.py"),
    ("Gate 17: Rust Monitor Workspace Tests", ["cargo", "test", "--manifest-path", os.path.join(ROOT, "monitor", "Cargo.toml"), "--workspace"]),
    ("Gate 18: Time-Travel Timeline, Process Picker & HTML/Speedscope Export", "test_timeline_export.py"),
    ("Gate 19: Native Debug Adapter Protocol (DAP stdio & TCP Co-Debug)", "test_dap.py"),
    ("Gate 20: Embedded Live Inspector Web UI, SSE & Co-Debug", "test_web_ui.py"),
    ("Gate 21: Read-Only UIA Inspector (uia_* tools)", "test_uia.py"),
    ("Gate 22: Clean-Room Source Navigation (navigate / THQBY LSP)", "test_navigate.py"),
    ("Gate 23: MCP Protocol Extensions (resources/prompts/completion/elicitation)", "test_protocol_ext.py"),
    ("Gate 24: Async Tasks (tools/call task augmentation)", "test_tasks.py"),
    ("Gate 25: Documentation Search (doc_search + ahk://docs resources)", "test_docs.py"),
    ("Gate 26: Library Catalog (library_list/info/search/import)", "test_library.py"),
    ("Gate 27: Tool Settings, Analytics, Journal & MCP Apps", "test_ops.py"),
    ("Gate 28: File Tools, Path Policy, Active-File & VS Code", "test_files.py"),
    ("Gate 29: Watch Validation & Rename Apply", "test_watch.py"),
    ("Gate 30: Assertion-Based MCP Evals", "test_evals.py"),
    ("Gate 31: Streamable HTTP MCP Transport + stdio non-regression", "test_http_mcp.py"),
    ("Gate 32: Scope-Aware Library Symbols (Rust ahk bridge)", "test_library_scope.py"),
    ("Gate 33: Keysharp Backend (oracle, --validate, DBGp launch, CLR bridge, attach)", "test_keysharp.py"),
    ("Gate 34: AutoIt v3 Backend (oracle, Au3Check, run, launch, safepoint)", "test_autoit.py"),
    ("Gate 35: AutoItX Automation Bridge (hosted DLL, AU3_* exports, x64+x86)", "test_autoitx.py"),
    ("Gate 36: AutoIt v3 vs Rust ahk (au3) Differential Parity", "test_autoit_parity.py"),
]


def main():
    results = []
    total_fail = 0
    t_all = time.time()

    for label, target in SUITES:
        if isinstance(target, list):
            name = os.path.basename(target[0]) + " monitor"
            cmd = target
        else:
            name = target
            cmd = [sys.executable, "-I", "-u", os.path.join(HERE, target)]
        print(f"=== Running {label} ({name}) ===", flush=True)
        t0 = time.time()
        proc = subprocess.run(cmd, check=False)
        dt = time.time() - t0
        ok = (proc.returncode == 0)
        if not ok:
            total_fail += 1
        results.append((label, name, ok, proc.returncode, dt))
        print(f"=== Finished {name}: {'PASS' if ok else 'FAIL'} ({dt:.2f}s) ===\n", flush=True)

    print("=== MASTER TEST SUMMARY ===")
    for label, script, ok, rc, dt in results:
        print(f"{'PASS' if ok else 'FAIL':4s}  {dt:6.2f}s  {script:26s}  {label}")
    print(f"Total time: {time.time() - t_all:.2f}s | Failing suites: {total_fail}/{len(SUITES)}")
    return 1 if total_fail else 0


if __name__ == "__main__":
    sys.exit(main())
