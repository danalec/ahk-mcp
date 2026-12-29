// MCP tool schemas for ToolRegistry.

#include "tools_internal.h"

namespace hub {

using detail::MakeTool;
using detail::Prop;

json::Value ToolRegistry::AllToolsList() const
{
    json::Value list = json::Value::Array();

    {
        json::Value props = json::Value::Object();
        props.Set("interpreter", Prop("string", "Oracle name (v1, v2, v2.1, h-v1, h-v2, auto) or path to AutoHotkey*.exe"));
        list.Push(MakeTool("version", "Return version, architecture, SHA-256, and capabilities of available oracles.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("action", Prop("string", "Operation: get (default) | set | clear | reload | save"));
        props.Set("oracle", Prop("string", "Target oracle name (v1, v1-x86, v2, v2-x86, v2.1, v2.1-x86, h-v1, h-v1-x86, h-v2, h-v2-x86, or custom name)"));
        props.Set("path", Prop("string", "Explicit executable path (AutoHotkey*.exe) for the specified oracle"));
        props.Set("sha256", Prop("string", "Override expected SHA-256 checksum (64 hex chars) for the specified oracle, or empty/null to clear"));
        props.Set("version", Prop("string", "Optional version label associated with a custom hash override"));
        props.Set("upstream_url", Prop("string", "Optional upstream URL or note associated with a custom hash override"));
        props.Set("adopt_current_hash", Prop("boolean", "Adopt the active binary's actual SHA-256 as the expected hash (for 'oracle', or all oracles if omitted)"));
        props.Set("oracles", Prop("object", "Bulk map of oracle -> path string OR {path?, sha256?, version?, upstreamUrl?, adopt_current_hash?}"));
        props.Set("hashes", Prop("object", "Bulk map of oracle -> sha256 string OR {sha256, version?, upstreamUrl?}"));
        props.Set("clear_path", Prop("boolean", "When action is clear, remove pinned executable path override(s) and re-run auto-discovery"));
        props.Set("clear_hash", Prop("boolean", "When action is clear, remove expected SHA-256 override(s) and revert to profiles/*.json"));
        props.Set("reload_profiles", Prop("boolean", "ReloadTier-1 JSON profiles from --profiles-dir and re-evaluate checksums"));
        props.Set("config_path", Prop("string", "Optional JSON config file path to reload from or save to (defaults to active config / oracles.json)"));
        props.Set("save", Prop("boolean", "Persist pinned oracle paths and SHA-256 hash overrides to config_path"));
        props.Set("rust_ahk", Prop("string", "Optional path to sibling Rust ahk.exe (or empty string to clear)"));
        list.Push(MakeTool("oracle_config", "Inspect, set, swap, persist, or clear per-version AutoHotkey executable paths and expected SHA-256 checksums live.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("action", Prop("string", "Operation: list (default) | add | remove | restart | refresh | save"));
        props.Set("name", Prop("string", "Upstream name (1-32 chars [A-Za-z0-9_-]); its tools are exposed as <prefix>__<tool>"));
        props.Set("spec", Prop("object", "Full mcpServers-style spec: {command, args, cwd, env} | {commandLine} | {url, headers} | {tcp: 'host:port', token}, plus optional prefix, exposure (direct|deferred), include, exclude, timeoutMs, startupTimeoutMs, disabled"));
        props.Set("exposure", Prop("string", "Exposure mode in tools/list: direct | deferred (defaults to direct in full profile, deferred in compact profile)"));
        props.Set("command", Prop("string", "stdio: executable or script (resolved on PATH; .cmd/.bat wrapped with cmd.exe)"));
        json::Value a = Prop("array", "stdio: command arguments");
        a.Set("items", Prop("string", "Argument"));
        props.Set("args", std::move(a));
        props.Set("commandLine", Prop("string", "stdio: full raw command line (alternative to command + args)"));
        props.Set("cwd", Prop("string", "stdio: working directory"));
        props.Set("env", Prop("object", "stdio: extra environment variables"));
        props.Set("url", Prop("string", "Streamable HTTP endpoint (http:// or https://)"));
        props.Set("headers", Prop("object", "HTTP headers (e.g. Authorization)"));
        props.Set("tcp", Prop("string", "Newline-delimited JSON-RPC over TCP: host:port"));
        props.Set("token", Prop("string", "Optional TCP token handshake ({\"token\":...} -> {\"ok\":true}), e.g. Rust ahk --serve"));
        props.Set("prefix", Prop("string", "Tool name prefix (defaults to name)"));
        json::Value inc = Prop("array", "Only expose these upstream tool names");
        inc.Set("items", Prop("string", "Tool name"));
        props.Set("include", std::move(inc));
        json::Value exc = Prop("array", "Hide these upstream tool names");
        exc.Set("items", Prop("string", "Tool name"));
        props.Set("exclude", std::move(exc));
        props.Set("timeout_ms", Prop("integer", "Per-call timeout (default 120000)"));
        props.Set("startup_timeout_ms", Prop("integer", "initialize + tools/list timeout (default 20000)"));
        props.Set("include_tools", Prop("boolean", "Include each upstream's exposed tool list in the response"));
        props.Set("save", Prop("boolean", "Persist the upstream set into the active config JSON (oracles.json) under 'upstreams'"));
        props.Set("config_path", Prop("string", "Optional config file path for save"));
        list.Push(MakeTool("upstream_config", "List, add, remove, restart, refresh, or persist third-party MCP servers aggregated by the hub (stdio, Streamable HTTP, or TCP).", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("upstream", Prop("string", "Upstream name"));
        props.Set("tool", Prop("string", "Original tool name on the upstream server"));
        props.Set("arguments", Prop("object", "Tool arguments"));
        props.Set("timeout_ms", Prop("integer", "Optional per-call timeout override"));
        list.Push(MakeTool("upstream_call", "Call any tool on an aggregated upstream MCP server by its original name (works even if the host cached tools/list).", std::move(props), {"upstream", "tool"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("source", Prop("string", "AutoHotkey source code to validate"));
        props.Set("file", Prop("string", "Optional file path instead of inline source"));
        props.Set("interpreter", Prop("string", "Oracle name (v1, v2, v2.1, h-v1, h-v2, auto) or path to AutoHotkey*.exe"));
        list.Push(MakeTool("check", "Parse and validate an AutoHotkey script without running it, returning line, column, error, and warnings.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("source", Prop("string", "AutoHotkey source code to run"));
        props.Set("file", Prop("string", "Optional file path instead of inline source"));
        props.Set("interpreter", Prop("string", "Oracle name (v1, v2, v2.1, h-v1, h-v2, auto) or path to AutoHotkey*.exe"));
        json::Value args_prop = Prop("array", "Arguments passed to A_Args in order");
        args_prop.Set("items", Prop("string", "Argument string"));
        props.Set("args", std::move(args_prop));
        props.Set("stdin", Prop("string", "Optional standard input string"));
        props.Set("cwd", Prop("string", "Optional working directory"));
        props.Set("env", Prop("object", "Optional environment variable overrides"));
        props.Set("timeout_ms", Prop("integer", "Timeout in milliseconds (default 60000)"));
        props.Set("trace", Prop("boolean", "Enable in-memory execution tracing and profiling"));
        json::Value wc = Prop("array", "Opt-in Win32/COM/DllCall categories to capture with trace: file | window | registry | dll | process | com | all | none");
        wc.Set("items", Prop("string", "Category name"));
        props.Set("win32_categories", std::move(wc));
        props.Set("render_gui", Prop("boolean", "Render script GUI windows on the target desktop instead of keeping them in memory (default false)"));
        props.Set("block_hooks", Prop("boolean", "Virtualize WH_KEYBOARD_LL/WH_MOUSE_LL and RegisterHotKey so non-headless runs do not grab host input (default false)"));
        props.Set("key_history", Prop("boolean", "Capture KeyHistory ring events (SendInput, keyhooks, RegisterHotKey) and return keyHistory in result (default false)"));
        list.Push(MakeTool("run", "Execute an AutoHotkey script in an isolated desktop with synchronous dialog capture.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("source", Prop("string", "Inline AutoHotkey source code"));
        props.Set("file", Prop("string", "Path to existing .ahk file"));
        props.Set("interpreter", Prop("string", "Oracle name (v1, v2, v2.1, h-v1, h-v2, auto) or path to AutoHotkey*.exe"));
        json::Value args_prop = Prop("array", "Arguments passed to A_Args");
        args_prop.Set("items", Prop("string", "Argument string"));
        props.Set("args", std::move(args_prop));
        props.Set("cwd", Prop("string", "Optional working directory"));
        props.Set("env", Prop("object", "Optional environment variable overrides"));
        props.Set("stop_on_entry", Prop("boolean", "Pause before executing line 1 (default true)"));
        props.Set("headless", Prop("boolean", "Run on isolated desktop (default true)"));
        props.Set("suppress_dialogs", Prop("boolean", "Capture and suppress MsgBox, FileSelect, and error dialogs in memory (default true)"));
        props.Set("render_gui", Prop("boolean", "Render script GUIs on screen immediately; when false (default), GUIs stay in memory until gui_render(action='show')"));
        props.Set("block_hooks", Prop("boolean", "Virtualize WH_KEYBOARD_LL/WH_MOUSE_LL and RegisterHotKey so headless=false debug sessions do not hijack host keys (default false)"));
        props.Set("trace", Prop("boolean", "Enable in-memory trace ring buffer"));
        list.Push(MakeTool("debug_launch", "Launch an AutoHotkey script under an unmodified oracle in live debug mode.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("debug_terminate", "Terminate a debug session and return collected output/dialogs.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        list.Push(MakeTool("debug_sessions", "List active and completed debug sessions.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("wait_ms", Prop("integer", "Milliseconds to wait for a breakpoint/exit before returning running (default 5000)"));
        list.Push(MakeTool("debug_continue", "Resume execution until breakpoint, exception, or exit.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("debug_pause", "Pause a running or idle-loop debug session.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("mode", Prop("string", "Step mode: into, over, or out (default over)"));
        props.Set("wait_ms", Prop("integer", "Wait timeout in milliseconds (default 10000)"));
        list.Push(MakeTool("debug_step", "Single-step execution (into, over, or out).", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("type", Prop("string", "Breakpoint type: line (default) or exception"));
        props.Set("file", Prop("string", "Source file path (defaults to main script)"));
        props.Set("line", Prop("integer", "1-based line number for line breakpoints"));
        props.Set("enabled", Prop("boolean", "Initial enabled state (default true)"));
        props.Set("temporary", Prop("boolean", "Auto-remove after first hit (default false)"));
        props.Set("condition", Prop("string", "Optional fast condition expression (e.g. 'i == 42')"));
        props.Set("hit_condition", Prop("string", "Optional hit-count operator: '==', '>=', or '%'"));
        props.Set("hit_value", Prop("integer", "Target hit count for hit_condition"));
        props.Set("log_message", Prop("string", "Logpoint template (logs to trace buffer without pausing; supports {var})"));
        list.Push(MakeTool("breakpoint_set", "Set a line, exception, conditional, hit-count, or logpoint breakpoint.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("breakpoint_list", "List active breakpoints in a debug session.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("id", Prop("integer", "Breakpoint ID"));
        list.Push(MakeTool("breakpoint_remove", "Remove a breakpoint by ID.", std::move(props), {"session_id", "id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("id", Prop("integer", "Breakpoint ID"));
        props.Set("state", Prop("string", "New state: enabled or disabled"));
        props.Set("line", Prop("integer", "Optional new line number"));
        list.Push(MakeTool("breakpoint_update", "Enable, disable, or move a breakpoint.", std::move(props), {"session_id", "id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("stack_get", "Return the full AHK call stack for a paused session.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("context", Prop("string", "Scope: local (default), global, or all"));
        props.Set("depth", Prop("integer", "Stack frame depth (default 0)"));
        props.Set("name", Prop("string", "Optional variable or property path (e.g. obj.key) to inspect specifically"));
        list.Push(MakeTool("vars_get", "Inspect local/global variables and nested objects at a stack frame.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("name", Prop("string", "Variable or property path"));
        props.Set("value", Prop("string", "New value as string"));
        props.Set("type", Prop("string", "Value type: string (default), integer, or float"));
        props.Set("context", Prop("string", "Scope: local (default) or global"));
        props.Set("depth", Prop("integer", "Stack frame depth (default 0)"));
        list.Push(MakeTool("var_set", "Mutate a variable or object property live in a paused debug session.", std::move(props), {"session_id", "name", "value"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("enabled", Prop("boolean", "Enable or disable tracing (default true)"));
        props.Set("clear", Prop("boolean", "Clear existing ring buffer and profiler counters (default false)"));
        props.Set("capacity", Prop("integer", "Optional new ring buffer capacity (power of 2, up to 4194304)"));
        props.Set("trace_calls", Prop("boolean", "Record function CallEnter/CallLeave transition events in ring trace"));
        json::Value wc = Prop("array", "Opt-in Win32/COM/DllCall boundary trace categories: file | window | registry | dll | process | com | all | none");
        wc.Set("items", Prop("string", "Category name"));
        props.Set("win32_categories", std::move(wc));
        list.Push(MakeTool("trace_control", "Start, stop, clear, resize, or toggle Win32/call boundary tracing on the in-memory flight recorder.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("since_seq", Prop("integer", "Only return events with seq >= since_seq"));
        props.Set("max_events", Prop("integer", "Maximum events to return from tail (default 200)"));
        props.Set("file_filter", Prop("string", "Optional substring filter on source filename"));
        props.Set("kind_filter", Prop("integer", "Optional EventKind filter (1=line, 2=logpoint, 3=breakpoint, 4=throw, 5=watchpoint, 6=win32, 7=call_enter, 8=call_leave)"));
        list.Push(MakeTool("trace_read", "Query events from the in-memory execution ring buffer.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("profile_get", "Return per-line hit counts, exclusive microsecond hotspots, and line coverage.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("pid", Prop("integer", "Process ID of an already-running AutoHotkey process"));
        props.Set("pause_on_attach", Prop("boolean", "Pause execution upon DBGp attach (default true)"));
        props.Set("trace", Prop("boolean", "Enable execution tracer on attach (default false)"));
        props.Set("trace_capacity", Prop("integer", "Optional ring buffer size (power of 2)"));
        props.Set("suppress_dialogs", Prop("boolean", "Enable IAT dialog shield on attached target (default true)"));
        props.Set("render_gui", Prop("boolean", "Keep existing GUI windows rendered on attach (default true; false suppresses subsequent shows)"));
        props.Set("block_hooks", Prop("boolean", "Virtualize WH_KEYBOARD_LL/WH_MOUSE_LL and RegisterHotKey on attach (default false)"));
        list.Push(MakeTool("debug_attach", "Attach non-invasively to a running AutoHotkey process and open an interactive debug session.", std::move(props), {"pid"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("debug_detach", "Detach debugger and payload hooks cleanly while leaving the target process running.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("filter", Prop("string", "Optional case-insensitive substring filter for symbol names"));
        list.Push(MakeTool("symbols_list", "List loaded source files, global variables, discovered functions, and executed lines.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("aspect", Prop("string", "Aspect to inspect: all | threads | hotkeys | timers | messages | guis | key_history | list_lines | dialogs"));
        list.Push(MakeTool("runtime_inspect", "Inspect live AutoHotkey runtime state (OS/AHK threads, GUIs, timers, list-lines, messages, dialogs).", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("action", Prop("string", "Action: list (default) | inspect (with child controls) | show | hide | configure"));
        props.Set("hwnd", Prop("string", "Optional target window handle (hex string e.g. '0x1234' or integer); omitted targets all tracked script GUIs"));
        props.Set("render_gui", Prop("boolean", "For action='configure': enable or disable automatic GUI rendering"));
        props.Set("suppress_dialogs", Prop("boolean", "For action='configure': enable or disable dialog/popup capture"));
        list.Push(MakeTool("gui_render", "Inspect in-memory script GUIs/controls without showing windows, or render/hide a GUI on demand during debugging.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID (required for live actions: read, clear, hotkeys, hooks, toggle_hooks, reclaim_hooks, dispatch; optional for conflicts)"));
        props.Set("action", Prop("string", "Action: read (default) | clear | hotkeys | hooks | toggle_hooks | reclaim_hooks | dispatch | conflicts"));
        props.Set("since_seq", Prop("integer", "For action='read': only return key events with seq >= since_seq"));
        props.Set("max_events", Prop("integer", "For action='read': maximum events from tail (default 200)"));
        props.Set("filter_key", Prop("string", "For action='read': case-insensitive key name substring filter"));
        props.Set("filter_type", Prop("string", "For action='read': filter by event kind (key_down|key_up|mouse_down|mouse_up|hotkey_trigger|synthetic_send|post_key|hook_install|hook_remove|hotkey_register|hotkey_unregister|conflict|debugger_dispatch)"));
        props.Set("enabled", Prop("boolean", "For action='toggle_hooks': true enables live OS hooks, false virtualizes/blocks them"));
        props.Set("reclaim", Prop("boolean", "For action='toggle_hooks': also reinstall active hooks at top of Windows LIFO hook chain"));
        props.Set("key", Prop("string", "For action='dispatch': key combo or name (e.g. 'F9', '^!k', 'Ctrl+Shift+P', 'Enter')"));
        props.Set("vk", Prop("integer", "For action='dispatch': optional numeric Windows VK code override"));
        props.Set("modifiers", Prop("string", "For action='dispatch': optional modifier string ('ctrl+alt', '^!', etc.)"));
        props.Set("event", Prop("string", "For action='dispatch': press (default) | down | up"));
        props.Set("source", Prop("string", "For action='dispatch': auto (default) | hotkey | ll_hook | post_message"));
        props.Set("source", Prop("string", "For action='conflicts': optional inline AHK script source to analyze statically"));
        props.Set("file", Prop("string", "For action='conflicts': optional path to .ahk script file to analyze"));
        json::Value files_prop = Prop("array", "For action='conflicts': multiple .ahk file paths to check for cross-script overlaps");
        files_prop.Set("items", Prop("string", "File path"));
        props.Set("files", std::move(files_prop));
        list.Push(MakeTool("key_history", "Inspect live/final KeyHistory, active hotkeys and WH_KEYBOARD_LL hooks, toggle/reclaim hooks, dispatch test keys, and detect keybinding conflicts.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("expr", Prop("string", "Variable name, dotted/indexed property, or expression to evaluate"));
        props.Set("context", Prop("string", "Scope when using DBGp property lookup: local (default) | global"));
        props.Set("depth", Prop("integer", "Stack frame depth (default 0)"));
        props.Set("vars", Prop("object", "AutoItX only: initial variables (name -> value) seeded for the AutoIt3 eval fallback"));
        list.Push(MakeTool("eval", "Evaluate a variable, object path, or expression safely inside the debugged target.", std::move(props), {"session_id", "expr"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "AutoItX automation session ID (from debug_launch with interpreter=autoitx)"));
        props.Set("func", Prop("string", "AU3_* function name without the AU3_ prefix (e.g. WinExists, ClipGet, ProcessExists). Omit to list available functions."));
        json::Value args_prop = Prop("array", "Positional arguments (strings/ints) matching the function signature");
        args_prop.Set("items", json::Value::Object());
        props.Set("args", std::move(args_prop));
        list.Push(MakeTool("autoitx", "Invoke a curated AutoItX automation function (AU3_*) in a hosted AutoItX session, or list them when func is omitted.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("func", Prop("string", "Name of a script function or built-in function to invoke"));
        json::Value args_prop = Prop("array", "Positional arguments to pass to the function");
        args_prop.Set("items", json::Value::Object());
        props.Set("args", std::move(args_prop));
        list.Push(MakeTool("call", "Invoke an AutoHotkey function on the target main thread safely and return its value.", std::move(props), {"session_id", "func"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("var", Prop("string", "Global/module variable name to watch using hardware debug register DR0..DR3"));
        props.Set("address", Prop("string", "Optional raw hex/integer memory address to watch instead of variable name"));
        props.Set("size", Prop("integer", "Watch width in bytes: 1, 2, 4, or 8 (x64)"));
        props.Set("mode", Prop("string", "Trigger mode: write (default) | readwrite | exec"));
        props.Set("pause_on_hit", Prop("boolean", "Pause DBGp automatically when the hardware watchpoint triggers (default false)"));
        list.Push(MakeTool("watchpoint_set", "Set a zero-overhead CPU hardware watchpoint (DR0..DR3) logging memory writes in the ring trace.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("slot", Prop("integer", "Hardware watchpoint slot 0..3 returned by watchpoint_set"));
        list.Push(MakeTool("watchpoint_remove", "Clear a hardware debug register watchpoint slot.", std::move(props), {"session_id", "slot"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("source", Prop("string", "AHK script source text"));
        props.Set("file", Prop("string", "Path to .ahk script file"));
        props.Set("interp_a", Prop("string", "First interpreter oracle (e.g. v2.1)"));
        props.Set("interp_b", Prop("string", "Second interpreter oracle (e.g. h-v2)"));
        json::Value args_prop = Prop("array", "Command-line arguments passed as A_Args");
        args_prop.Set("items", Prop("string", "Argument"));
        props.Set("args", std::move(args_prop));
        props.Set("timeout_ms", Prop("integer", "Per-run timeout in milliseconds (default 15000)"));
        props.Set("trace_capacity", Prop("integer", "Optional trace ring capacity (power of 2)"));
        list.Push(MakeTool("diff_trace", "Run a script under two interpreters with flight recording enabled and report the first execution divergence.", std::move(props), {"interp_a", "interp_b"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("rescan", Prop("boolean", "Force re-probing --ghydra-url / GHYDRA_MCP_URL / 127.0.0.1:8192..8207 (default false)"));
        list.Push(MakeTool("ghydra_status", "Check optional GhydraMCP REST connection, active Ghidra program metadata, and imageBase.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("target", Prop("string", "Runtime VA/RVA hex address (e.g. 0x7FF612340000) or function FQN/name"));
        props.Set("runtime_base", Prop("string", "Optional runtime module base VA for VA->RVA->Ghidra rebasing (hex string or integer)"));
        list.Push(MakeTool("ghydra_decompile", "Decompile a native AutoHotkey function by symbol name or rebased runtime address via GhydraMCP.", std::move(props), {"target"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("target", Prop("string", "Address (hex, rebased if runtime_base provided) or string query to search in Ghidra"));
        props.Set("runtime_base", Prop("string", "Optional runtime module base VA for rebasing"));
        props.Set("direction", Prop("string", "XRef direction for addresses: to (default) | from"));
        list.Push(MakeTool("ghydra_xrefs", "Query cross-references to/from an address or search strings in GhydraMCP.", std::move(props), {"target"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("crash_report", Prop("object", "Crash report object returned by run/check/debug_sessions"));
        props.Set("session_id", Prop("string", "Or specify a crashed debug session ID to pull its crashReport automatically"));
        list.Push(MakeTool("ghydra_sync_crash", "Rebase crash faultLocation and nativeBacktrace RVAs into Ghidra and annotate them with AHK line comments.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("oracle", Prop("string", "Oracle name to label the synthesized Tier-1 profile"));
        list.Push(MakeTool("ghydra_discover_profile", "Query GhydraMCP functions/data endpoints to synthesize a Tier-1 JSON offset profile skeleton.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("address", Prop("string", "Target virtual address (hex string e.g. 0x7FF600001000 or integer)"));
        props.Set("size", Prop("integer", "Byte count to read (1..65536, default 64)"));
        props.Set("format", Prop("string", "Optional decoded view: hex (default) | ascii | utf16 | u32 | u64"));
        list.Push(MakeTool("memory_read", "Safely inspect raw virtual memory bytes and region protection inside the target process.", std::move(props), {"session_id", "address"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("modules_list", "List loaded DLL/EXE base addresses and discovered runtime symbol/RVA layout for Ghidra correlation.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("dialect", Prop("string", "Rust ahk dialect: v1 | v2 (default) | v2.1 | h1 | h2 | ks | ks20 | au3"));
        props.Set("name", Prop("string", "Optional symbol/built-in name (e.g. StrLen, Array.Push) to inspect state and behavior"));
        list.Push(MakeTool("rust_ahk_surface", "Query the sibling Rust ahk MCP `surface` tool for language surface coverage and probes.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        json::Value cases_prop = Prop("array", "List of probe cases ({name?, source?, file?, args?})");
        cases_prop.Set("items", json::Value::Object());
        props.Set("cases", std::move(cases_prop));
        json::Value interps_prop = Prop("array", "Interpreters to compare (e.g. v1, v2, v2.1, h-v2, autoit, keysharp, rust-v2, rust-v2.1, rust-au3); defaults to primary oracles + rust-v2.1");
        interps_prop.Set("items", Prop("string", "Interpreter name"));
        props.Set("interpreters", std::move(interps_prop));
        props.Set("mode", Prop("string", "Probe mode: check (default) | run"));
        json::Value wc = Prop("array", "Optional Win32 categories when mode == run");
        wc.Set("items", Prop("string", "Category name"));
        props.Set("win32_categories", std::move(wc));
        props.Set("trace", Prop("boolean", "Enable execution tracing when mode == run"));
        props.Set("timeout_ms", Prop("integer", "Per-run timeout in milliseconds (default 15000)"));
        list.Push(MakeTool("probe_matrix", "Run a batch of scripts across multiple vanilla and Rust AHK interpreters and report parity or behavioral divergences.", std::move(props), {"cases"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("query", Prop("string", "Natural language, keyword, or wildcard query (e.g. 'hardware watchpoint', 'decompile crash RVA', 'ghydra_*')"));
        props.Set("upstream", Prop("string", "Optional source filter: 'builtin' or upstream name/prefix"));
        props.Set("limit", Prop("integer", "Maximum matches to return (default 8, max 25)"));
        props.Set("include_schema", Prop("boolean", "Include full JSON inputSchema in each match (default false)"));
        list.Push(MakeTool("tool_search", "Search built-in and aggregated upstream tools via BM25 + optional semantic rerank.", std::move(props), {"query"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("name", Prop("string", "Target tool name (built-in or <prefix>__<tool>)"));
        props.Set("arguments", Prop("object", "Arguments object passed to the target tool"));
        list.Push(MakeTool("tool_call", "Invoke any indexed built-in or upstream tool by name (essential in compact profile).", std::move(props), {"name"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("id", Prop("string", "Artifact handle (e.g. 'art-0001') or 'list' to enumerate stored artifacts"));
        props.Set("action", Prop("string", "Optional action: query (default) | list | delete"));
        props.Set("list", Prop("boolean", "List all live artifacts in RAM/disk store"));
        props.Set("mode", Prop("string", "Inspection mode: stats (default) | slice | path | search"));
        props.Set("path", Prop("string", "JSON dot/bracket selector (e.g. 'crashReport.registers', 'events[0..5]')"));
        props.Set("offset", Prop("integer", "0-based start offset for mode='slice' (default 0)"));
        props.Set("limit", Prop("integer", "Maximum items/lines/matches to return"));
        props.Set("query", Prop("string", "Search query or regex pattern for mode='search'"));
        props.Set("regex", Prop("boolean", "Treat query as ECMAScript regex (default false)"));
        props.Set("context", Prop("integer", "Neighboring index window (0..5, default 1) for mode='search'"));
        props.Set("persist", Prop("boolean", "Persist artifact JSON to --artifacts-dir (or temp dir) for cross-agent handoff"));
        list.Push(MakeTool("artifact_query", "Inspect, slice, path-select, or BM25/regex-search spilled large tool artifacts.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        json::Value nodes_prop = Prop("array", "DAG nodes: [{id, tool, args?, depends_on?, when?, on_error?, timeout_ms?}]");
        nodes_prop.Set("items", json::Value::Object());
        props.Set("nodes", std::move(nodes_prop));
        props.Set("preset", Prop("string", "Named pipeline preset from config 'pipelines'"));
        props.Set("vars", Prop("object", "Input variables substituted via ${vars.<name>}"));
        json::Value rn_prop = Prop("array", "Node IDs to return (defaults to leaf nodes)");
        rn_prop.Set("items", Prop("string", "Node ID"));
        props.Set("return_nodes", std::move(rn_prop));
        props.Set("select", Prop("object", "Per-node projected field paths: {nodeId: ['ok', 'crashReport.faultLocation']}"));
        props.Set("max_concurrency", Prop("integer", "Worker threads 1..8 (default 4)"));
        props.Set("timeout_ms", Prop("integer", "Pipeline-wide timeout in milliseconds"));
        props.Set("save_artifacts", Prop("boolean", "Store full intermediate node outputs into ArtifactStore"));
        props.Set("list_presets", Prop("boolean", "List configured pipeline presets"));
        props.Set("action", Prop("string", "Optional action: run (default) | list"));
        list.Push(MakeTool("pipeline_run", "Execute a declarative DAG of built-in and upstream tools in parallel with typed ${steps.*} interpolation and field projection.", std::move(props), {}));
    }

    {
        json::Value props = json::Value::Object();
        list.Push(MakeTool("debug_processes", "List running AutoHotkey processes on this host with PID, bitness, executable path, and window title for 1-click attach.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("last_ms", Prop("integer", "Optional trailing time window in milliseconds (e.g. 200 for the last 200ms before error/pause)"));
        props.Set("max_events", Prop("integer", "Maximum unified timeline events to return (default 2000)"));
        props.Set("include_sources", Prop("boolean", "Include source file lines referenced by the trace (default true)"));
        props.Set("capture_snapshot", Prop("boolean", "Record a fresh state snapshot (frame/locals/dialogs) into the session timeline before reading (default false)"));
        list.Push(MakeTool("timeline_read", "Aggregate execution trace, Win32 APIs, KeyHistory, suppressed dialogs, crash data, and snapshots into a chronological time-travel timeline.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("format", Prop("string", "Export format: html (default self-contained interactive scrubber + flamegraph) | speedscope (Speedscope JSON)"));
        props.Set("output_path", Prop("string", "Optional destination file path (defaults to %TEMP%\\ahk-mcp-trace-<sid>.*)"));
        props.Set("last_ms", Prop("integer", "Optional trailing time window in milliseconds"));
        props.Set("max_events", Prop("integer", "Maximum timeline events to include (default 4000)"));
        list.Push(MakeTool("trace_export", "Export an interactive self-contained HTML trace/time-travel viewer or Speedscope JSON profile.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("action", Prop("string", "Action: status (default) | start | stop"));
        props.Set("ui_port", Prop("integer", "Loopback HTTP port for Live Inspector Web UI (default 7331, 0 = ephemeral)"));
        props.Set("dap_port", Prop("integer", "Optional loopback TCP port to start DAP co-debug server (0 = ephemeral)"));
        props.Set("open_browser", Prop("boolean", "Open the Live Inspector URL in the default browser after start (default false)"));
        list.Push(MakeTool("debug_ui", "Inspect, start, or stop the embedded Live Inspector Web UI and TCP DAP co-debug endpoint.", std::move(props), {}));
    }

    {
        json::Value props = json::Value::Object();
        props.Set("title_filter", Prop("string", "Only windows whose title contains this substring (case-insensitive)"));
        props.Set("include_invisible", Prop("boolean", "Include hidden/cloaked windows (default false)"));
        props.Set("timeout_ms", Prop("integer", "Hard timeout (default 10000, 500..60000)"));
        list.Push(MakeTool("uia_windows", "List top-level windows (hwnd, title, process, rect, visibility state) as the entry point for read-only UI Automation inspection.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("hwnd", Prop("integer", "Target window handle (from uia_windows)"));
        props.Set("title", Prop("string", "Alternative to hwnd: substring of the window title"));
        props.Set("depth", Prop("integer", "Max walk depth (default 4, 1..16; raise to 10-14 for Electron/WebView2)"));
        props.Set("max_nodes", Prop("integer", "Node budget (default 400, 1..2000)"));
        props.Set("interactive_only", Prop("boolean", "Control view only (default true); false = raw view"));
        props.Set("from_path", Prop("string", "Resume a truncated walk from this @path continuation"));
        props.Set("timeout_ms", Prop("integer", "Hard timeout (default 10000)"));
        list.Push(MakeTool("uia_tree", "Walk a window's read-only UI Automation tree; one compact line per control ending in a durable @path selector (Type[#AutomationId|$ClassName|\"Name\"][:N]). Never invokes patterns.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("query", Prop("string", "Substring matched against Name then AutomationId (case-insensitive)"));
        props.Set("hwnd", Prop("integer", "Target window handle"));
        props.Set("title", Prop("string", "Alternative to hwnd: window title substring"));
        props.Set("control_type", Prop("string", "Restrict to a control type name (Button, Edit, ...)"));
        props.Set("depth", Prop("integer", "Max search depth (default 8, 1..16)"));
        props.Set("limit", Prop("integer", "Max ranked matches (default 10, 1..50)"));
        props.Set("timeout_ms", Prop("integer", "Hard timeout (default 10000)"));
        list.Push(MakeTool("uia_find", "Find controls by name/AutomationId substring; ranked matches each with a durable @path. Read-only.", std::move(props), {"query"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("hwnd", Prop("integer", "Target window handle"));
        props.Set("title", Prop("string", "Alternative to hwnd: window title substring"));
        props.Set("path", Prop("string", "Durable @path of the control (omit for the window root)"));
        props.Set("timeout_ms", Prop("integer", "Hard timeout (default 10000)"));
        list.Push(MakeTool("uia_element", "Full read-only dump of one control: properties, bounding rect, pattern availability with live state, and a suggested (unvalidated) AHK v2 snippet.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("x", Prop("integer", "Screen x (with y); omit to use the current cursor position"));
        props.Set("y", Prop("integer", "Screen y (with x)"));
        props.Set("timeout_ms", Prop("integer", "Hard timeout (default 10000)"));
        list.Push(MakeTool("uia_under_cursor", "Dump the read-only UIA element under the cursor (or at given x,y).", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("hwnd", Prop("integer", "Target window handle"));
        props.Set("title", Prop("string", "Alternative to hwnd: window title substring"));
        props.Set("path", Prop("string", "Durable @path of the control to outline (omit for the window root)"));
        props.Set("rect", Prop("object", "Explicit rectangle {x,y,w,h} to outline instead of resolving an element"));
        props.Set("duration_ms", Prop("integer", "Overlay lifetime (default 2000, 200..10000)"));
        props.Set("timeout_ms", Prop("integer", "Hard timeout (default 10000)"));
        list.Push(MakeTool("uia_highlight", "Draw a click-through, auto-expiring border around a control to confirm the selector. Creates only our own overlay; cannot take focus or swallow input.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("action", Prop("string", "symbols (default) | definition | references | hover | workspace_symbols | rename"));
        props.Set("file", Prop("string", "Target .ahk file (required except for workspace_symbols)"));
        props.Set("line", Prop("integer", "1-based line for definition/references/hover/rename"));
        props.Set("character", Prop("integer", "1-based column for definition/references/hover/rename"));
        props.Set("symbol", Prop("string", "Symbol name (fallback when no position; used by approximate engine)"));
        props.Set("query", Prop("string", "Query for workspace_symbols"));
        props.Set("new_name", Prop("string", "New identifier for rename (returns a preview; no files written)"));
        props.Set("server_path", Prop("string", "Override path to THQBY server/dist/server.js (else auto-discovered)"));
        props.Set("node_path", Prop("string", "Override path to node.exe"));
        props.Set("timeout_ms", Prop("integer", "Per-request timeout (default 15000)"));
        props.Set("engine", Prop("string", "auto (default) | lsp (require server) | text (force approximate fallback)"));
        props.Set("debug_raw", Prop("boolean", "Include the raw LSP result (diagnostics)"));
        props.Set("apply", Prop("boolean", "For rename: write the WorkspaceEdit to allowlisted files (default false = preview only)"));
        list.Push(MakeTool("navigate", "Source navigation via a clean-room LSP client (THQBY v2 server spawned as an external process): symbols, definition, references, hover, workspace symbols, rename preview. Falls back to approximate text search (marked approximate) when no server is available.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("query", Prop("string", "Search terms (BM25 over name/signature/description)"));
        props.Set("kind", Prop("string", "Filter by kind: Function | Variable | Class | Method"));
        props.Set("limit", Prop("integer", "Max ranked matches (default 10, 1..100)"));
        props.Set("corpus", Prop("string", "Corpus JSON path (else AHK_MCP_DOCS_FILE or oracles/docs/ahk_docs.json)"));
        list.Push(MakeTool("doc_search", "Search a runtime-loaded AutoHotkey documentation corpus (BM25). The corpus is fetched at runtime into gitignored oracles/docs/ (never bundled); returns a fetch hint when absent.", std::move(props), {"query"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("query", Prop("string", "Filter libraries by name/description/category substring"));
        props.Set("category", Prop("string", "Filter by category (parent directory name)"));
        props.Set("dirs", Prop("array", "Library directories to scan (else AHK_MCP_LIB_DIRS or default Lib dirs)"));
        list.Push(MakeTool("library_list", "List AutoHotkey libraries (.ahk) in configured directories with symbol counts, classes and #Include dependencies.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("name", Prop("string", "Library name (filename without extension)"));
        props.Set("path", Prop("string", "Library file path (alternative to name)"));
        props.Set("dirs", Prop("array", "Library directories to scan"));
        list.Push(MakeTool("library_info", "Detailed metadata for one library: functions, classes, methods, hotkeys, labels and #Include dependencies (heuristic parse).", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("query", Prop("string", "Symbol name substring to search across libraries"));
        props.Set("limit", Prop("integer", "Max ranked matches (default 20, 1..100)"));
        props.Set("dirs", Prop("array", "Library directories to scan"));
        list.Push(MakeTool("library_search", "Fuzzy symbol search across all scanned libraries (exact match ranked above substring).", std::move(props), {"query"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("name", Prop("string", "Library name to import"));
        props.Set("path", Prop("string", "Library file path (alternative to name)"));
        props.Set("target_dir", Prop("string", "Destination directory for the copied library"));
        props.Set("dirs", Prop("array", "Library directories to scan for the source"));
        props.Set("apply", Prop("boolean", "Actually write the copy (default false = preview only)"));
        props.Set("overwrite", Prop("boolean", "Allow replacing an existing destination file (default false)"));
        list.Push(MakeTool("library_import", "Import (copy) a library into target_dir with a provenance/attribution header. Preview by default; apply:true writes, refuses silent overwrite unless overwrite:true.", std::move(props), {"target_dir"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("action", Prop("string", "get (default) | disable | enable | alias | unalias | reset"));
        props.Set("tool", Prop("string", "Tool name for disable/enable"));
        props.Set("alias", Prop("string", "Alias name for alias/unalias"));
        props.Set("target", Prop("string", "Target tool name for alias"));
        list.Push(MakeTool("tool_settings", "Per-tool settings: disable/enable tools and manage name aliases (also via AHK_MCP_DISABLED_TOOLS / AHK_MCP_TOOL_ALIASES). Disabled tools are hidden from tools/list and rejected by tools/call.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("action", Prop("string", "summary (default) | reset"));
        list.Push(MakeTool("analytics", "Usage analytics: per-tool call/success/fail counts and average duration. A rotating debug journal is written to logs/ahk-mcp.log.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("file", Prop("string", "File path (must be inside an allowed root)"));
        list.Push(MakeTool("file_view", "Read a file's contents (allowlisted roots; symlink-resolved).", std::move(props), {"file"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("dir", Prop("string", "Directory to list (default .)"));
        props.Set("pattern", Prop("string", "Glob pattern (default *)"));
        list.Push(MakeTool("file_list", "List files in an allowlisted directory.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("file", Prop("string", "File path to create (allowlisted)"));
        props.Set("content", Prop("string", "File contents"));
        props.Set("overwrite", Prop("boolean", "Allow replacing an existing file (default false)"));
        list.Push(MakeTool("file_create", "Create a file within allowed roots; refuses silent overwrite unless overwrite:true.", std::move(props), {"file"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("file", Prop("string", "File path to edit (allowlisted)"));
        props.Set("old_string", Prop("string", "Exact text to replace"));
        props.Set("new_string", Prop("string", "Replacement text"));
        props.Set("replace_all", Prop("boolean", "Replace all occurrences (required when old_string is ambiguous)"));
        list.Push(MakeTool("file_edit", "Exact string replacement in an allowlisted file; rejects ambiguous matches unless replace_all:true.", std::move(props), {"file", "old_string"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("action", Prop("string", "get (default) | set"));
        props.Set("file", Prop("string", "Active file path for set (allowlisted)"));
        list.Push(MakeTool("active_file", "Get or set the active editor file other tools can default to.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("file", Prop("string", "File to open in VS Code (allowlisted)"));
        list.Push(MakeTool("vscode_open", "Open a file in VS Code (code on PATH).", std::move(props), {"file"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("file", Prop("string", "File to diagnose"));
        list.Push(MakeTool("vscode_problems", "Return validation diagnostics for a file (via the check engines).", std::move(props), {"file"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("action", Prop("string", "start | stop | status (default)"));
        props.Set("file", Prop("string", "File to watch (allowlisted; required for start/stop)"));
        list.Push(MakeTool("watch_validate", "Watch a file and re-run validation on change (mtime polling). start/stop/status; status returns the latest check result per watched file.", std::move(props), {}));
    }

    json::Value out = json::Value::Object();
    out.Set("tools", std::move(list));
    return out;
}

} // namespace hub
