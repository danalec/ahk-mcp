// SPDX-License-Identifier: AGPL-3.0-only

//! `ahk-mcp-monitor` — Floating VST-patchbay MCP semaphore, SHA-256 hash & parity monitor.
//!
//! Run without arguments to launch the floating hardware patchbay window, or use:
//!   --check              Headless semaphore & binary-hash summary (exit 0/1)
//!   --json               Headless JSON health report (exit 0/1)
//!   --smoke              Run live syntax-check parity test (`x := 1 + 1`)
//!   --mini               Start in Compact Mini-Rack mode (`560x48`)
//!   --theme <name>       Theme: obsidian | amber | nord | oled
//!   --probe-lazy         Include lazy/manual npx/uvx servers in initial auto-probe
//!   --dump-bmp <path>    Render the full patchbay frame to a 24-bit BMP and exit
//!   --dump-mini-bmp <p>  Render the mini-rack frame to a 24-bit BMP and exit

mod discover;
mod prober;
mod settings_store;

use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::sync::mpsc;
use std::time::{Duration, Instant};

use ahk_mcp_monitor_core::config::{LoadedConfig, TransportSpec, sanitize_display_target};
use ahk_mcp_monitor_core::hit::{CursorKind, HitTarget, cursor_for, hit_test};
use ahk_mcp_monitor_core::json::{JsonValue, to_json_string};
use ahk_mcp_monitor_core::model::{
    AppState, FilterMode, HashMatchState, NodeKind, ParityResult, ParityState, ProbeUpdate,
};
#[cfg(windows)]
use ahk_mcp_monitor_core::placement::Anchor;
use ahk_mcp_monitor_core::raster::Surface;
use ahk_mcp_monitor_core::render::render_frame;
use ahk_mcp_monitor_core::theme::{SHADOW_PAD, ThemeId, palette};

struct CliOpts {
    config: Option<PathBuf>,
    oracles: Option<PathBuf>,
    all: bool,
    check: bool,
    json: bool,
    smoke: bool,
    mini: bool,
    probe_lazy: bool,
    theme: Option<ThemeId>,
    dump_bmp: Option<PathBuf>,
    dump_mini_bmp: Option<PathBuf>,
    no_probe: bool,
    interval_secs: Option<u64>,
    list_themes: bool,
    help: bool,
}

fn parse_args() -> Result<CliOpts, String> {
    let args: Vec<String> = env::args().collect();
    let mut opts = CliOpts {
        config: None,
        oracles: None,
        all: false,
        check: false,
        json: false,
        smoke: false,
        mini: false,
        probe_lazy: false,
        theme: None,
        dump_bmp: None,
        dump_mini_bmp: None,
        no_probe: false,
        interval_secs: None,
        list_themes: false,
        help: false,
    };

    let mut i = 1;
    while i < args.len() {
        match args[i].as_str() {
            "--config" => {
                if i + 1 >= args.len() {
                    return Err(String::from("--config requires a path"));
                }
                i += 1;
                opts.config = Some(PathBuf::from(&args[i]));
            }
            "--oracles" => {
                if i + 1 >= args.len() {
                    return Err(String::from("--oracles requires a path"));
                }
                i += 1;
                opts.oracles = Some(PathBuf::from(&args[i]));
            }
            "--all" => opts.all = true,
            "--check" => opts.check = true,
            "--json" => opts.json = true,
            "--smoke" => opts.smoke = true,
            "--mini" => opts.mini = true,
            "--probe-lazy" => opts.probe_lazy = true,
            "--theme" => {
                if i + 1 >= args.len() {
                    return Err(String::from("--theme requires a theme name"));
                }
                i += 1;
                opts.theme =
                    Some(ThemeId::from_name(&args[i]).ok_or_else(|| {
                        format!("unknown theme '{}' (see --list-themes)", args[i])
                    })?);
            }
            "--list-themes" => opts.list_themes = true,
            "--dump-bmp" => {
                if i + 1 >= args.len() {
                    return Err(String::from("--dump-bmp requires a file path"));
                }
                i += 1;
                opts.dump_bmp = Some(PathBuf::from(&args[i]));
            }
            "--dump-mini-bmp" => {
                if i + 1 >= args.len() {
                    return Err(String::from("--dump-mini-bmp requires a file path"));
                }
                i += 1;
                opts.dump_mini_bmp = Some(PathBuf::from(&args[i]));
            }
            "--no-probe" => opts.no_probe = true,
            "--interval" => {
                if i + 1 >= args.len() {
                    return Err(String::from("--interval requires a number of seconds"));
                }
                i += 1;
                let secs = args[i]
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --interval value '{}'", args[i]))?;
                opts.interval_secs = Some(secs);
            }
            "--help" | "-h" => opts.help = true,
            other => return Err(format!("unknown argument '{other}' (use --help)")),
        }
        i += 1;
    }
    Ok(opts)
}

fn print_help() {
    println!(
        "ahk-mcp-monitor — Floating VST-patchbay MCP semaphore, SHA-256 & parity monitor\n\n\
         USAGE:\n\
         \tahk-mcp-monitor [OPTIONS]\n\n\
         OPTIONS:\n\
         \t--config <path>       Path to mcp_config.json\n\
         \t--oracles <path>      Path to oracles.json\n\
         \t--all                 Show all configured MCP servers (default: AHK ecosystem)\n\
         \t--check               Headless semaphore, hash & routing summary (exit 0/1)\n\
         \t--json                Headless JSON health report (exit 0/1)\n\
         \t--smoke               Run live syntax-check parity smoke (`x := 1 + 1`)\n\
         \t--mini                Start in Compact Mini-Rack toolbar mode (560x48)\n\
         \t--theme <name>        Theme name (see --list-themes; default: obsidian)\n\
         \t--list-themes         List all built-in studio VST themes and exit\n\
         \t--probe-lazy          Also auto-probe lazy npx/uvx servers at startup\n\
         \t--dump-bmp <path>     Render full VST patchbay frame to 24-bit BMP and exit\n\
         \t--dump-mini-bmp <p>   Render Compact Mini-Rack frame to 24-bit BMP and exit\n\
         \t--no-probe            Skip live probing (useful with --dump-bmp)\n\
         \t--interval <secs>     Auto-reprobe interval in GUI mode (0 = manual)\n\
         \t-h, --help            Show this help message"
    );
}

fn resolve_oracles_path(explicit_oracles: Option<&Path>) -> Option<PathBuf> {
    explicit_oracles
        .map(PathBuf::from)
        .or_else(discover::find_default_oracles_json)
}

fn resolve_hub_bin_dir(cfg: &LoadedConfig) -> Option<PathBuf> {
    for srv in &cfg.servers {
        if srv.name.eq_ignore_ascii_case("ahk-mcp")
            && let TransportSpec::Stdio { command, .. } = &srv.transport
        {
            let p = Path::new(command);
            if p.is_file()
                && let Some(dir) = p.parent()
            {
                return Some(dir.to_path_buf());
            }
        }
    }
    if let Ok(exe) = env::current_exe()
        && let Some(dir) = exe.parent()
        && dir.join("ahk-mcp.exe").is_file()
    {
        return Some(dir.to_path_buf());
    }
    if let Ok(cwd) = env::current_dir() {
        let b = cwd.join("bin");
        if b.join("ahk-mcp.exe").is_file() {
            return Some(b);
        }
    }
    None
}

fn refresh_hashes(state: &mut AppState) {
    let hub_dir = resolve_hub_bin_dir(&state.config);
    state.set_local_hashes(prober::verify_oracle_hashes(&state.config.oracles));
    state.set_hub_hashes(prober::verify_hub_binaries(
        &state.config,
        hub_dir.as_deref(),
    ));
}

fn collect_watch_paths(
    state: &AppState,
    opts: &CliOpts,
    oracles_path: Option<&Path>,
) -> Vec<PathBuf> {
    let mut out = Vec::new();
    if let Some(p) = opts
        .config
        .clone()
        .or_else(discover::find_default_mcp_config)
    {
        out.push(p);
    }
    if let Some(op) = oracles_path {
        out.push(op.to_path_buf());
    }
    for o in &state.config.oracles {
        if !o.path.is_empty() {
            let p = PathBuf::from(&o.path);
            if !out.contains(&p) {
                out.push(p);
            }
        }
    }
    if let Some(dir) = resolve_hub_bin_dir(&state.config) {
        for name in [
            "ahk-mcp.exe",
            "ahk-mcp-agent-x64.dll",
            "ahk-mcp-agent-x86.dll",
        ] {
            let p = dir.join(name);
            if p.is_file() && !out.contains(&p) {
                out.push(p);
            }
        }
    }
    out
}

fn dump_surface_bmp(state: &AppState, path: &Path) -> Result<(), String> {
    let (cw, ch) = state.canvas_model_size();
    let mut surface = Surface::new(cw as u32, ch as u32, 100);
    render_frame(&mut surface, state, 12);
    let bg = palette(state.theme).well_bg & 0x00FF_FFFF;
    let bytes = surface.encode_bmp_24(bg);
    fs::write(path, bytes).map_err(|e| format!("failed to write BMP {}: {e}", path.display()))
}

fn save_gui_snapshot(state: &AppState) -> Result<PathBuf, String> {
    let base_dir = env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(|d| d.to_path_buf()))
        .unwrap_or_else(env::temp_dir);
    let out = base_dir.join("ahk-mcp-patchbay.bmp");
    dump_surface_bmp(state, &out)?;
    Ok(out)
}

fn toggle_selected_tools(state: &mut AppState) {
    state.inspector_tools_mode = !state.inspector_tools_mode;
    state.inspector_tool_page = 0;
    if !state.inspector_tools_mode {
        state.tool_filter.clear();
    }
}

fn step_tools_page(state: &mut AppState, delta: isize) {
    let sel_idx = state.selected_node.or(state.hovered_node).unwrap_or(0);
    let count = state
        .nodes
        .get(sel_idx)
        .map(|n| state.filtered_tools(n).len())
        .unwrap_or(0);
    let total_pages = count.div_ceil(6);
    if total_pages <= 1 {
        state.inspector_tool_page = 0;
        return;
    }
    if delta < 0 {
        state.inspector_tool_page = state.inspector_tool_page.saturating_sub(1);
    } else if state.inspector_tool_page + 1 < total_pages {
        state.inspector_tool_page += 1;
    } else {
        state.inspector_tool_page = 0;
    }
}

#[cfg(windows)]
fn tray_status_signature(state: &AppState) -> (u32, String) {
    let rgb = if state.probing_active || matches!(state.parity_state, ParityState::Running) {
        0xFF_00_C2_FF
    } else if state.count_err > 0
        || matches!(state.hash_state, HashMatchState::Mismatch)
        || matches!(state.parity_state, ParityState::Diff)
    {
        0xFF_FF_42_54
    } else if state.count_warn > 0 || matches!(state.parity_state, ParityState::Partial) {
        0xFF_FF_B0_20
    } else if state.count_ok > 0 {
        0xFF_26_E3_7A
    } else {
        0xFF_7A_84_96
    };
    let tip = format!(
        "AHK-MCP: OK={} WARN={} ERR={} | SHA:{}/{}",
        state.count_ok, state.count_warn, state.count_err, state.hash_matched, state.hash_total
    );
    (rgb, tip)
}

fn print_themes() {
    println!("Built-in studio VST themes ({}):", ThemeId::ALL.len());
    for &t in ThemeId::ALL {
        println!(
            "  {:<12} [{:<4}]  {}",
            t.name(),
            t.short_label(),
            t.display_name()
        );
    }
}

fn has_headless_failure(state: &AppState) -> bool {
    state.count_err > 0
        || state.hash_state == HashMatchState::Mismatch
        || state.parity_state == ParityState::Diff
}

fn main() -> ExitCode {
    let opts = match parse_args() {
        Ok(o) => o,
        Err(e) => {
            eprintln!("ahk-mcp-monitor: {e}");
            return ExitCode::FAILURE;
        }
    };
    if opts.help {
        print_help();
        return ExitCode::SUCCESS;
    }
    if opts.list_themes {
        print_themes();
        return ExitCode::SUCCESS;
    }

    let cfg = discover::load_workspace_config(opts.config.as_deref(), opts.oracles.as_deref());
    let oracles_path = resolve_oracles_path(opts.oracles.as_deref());
    let filter = if opts.all {
        FilterMode::All
    } else {
        FilterMode::Ahk
    };
    let mut state = AppState::new(cfg, filter);
    if opts.mini {
        state.compact_mode = true;
    }
    if let Some(t) = opts.theme {
        state.theme = t;
    }
    if !opts.no_probe {
        refresh_hashes(&mut state);
    }
    state.set_live_hub(discover::discover_live_hub());

    if opts.check || opts.json || opts.dump_bmp.is_some() || opts.dump_mini_bmp.is_some() {
        if !opts.no_probe {
            let specs = state.auto_probe_specs(opts.probe_lazy);
            let updates = prober::probe_all_blocking(&specs);
            for upd in updates {
                state.apply_update(upd);
            }
            if opts.smoke {
                let visible: Vec<_> = state
                    .visible_server_indices()
                    .into_iter()
                    .map(|i| state.config.servers[i].clone())
                    .collect();
                state.set_parity_results(prober::run_parity_smoke(&visible));
            }
        }

        if opts.dump_bmp.is_some() || opts.dump_mini_bmp.is_some() {
            let orig_compact = state.compact_mode;
            if let Some(bmp_path) = &opts.dump_bmp {
                state.compact_mode = false;
                if let Err(e) = dump_surface_bmp(&state, bmp_path) {
                    eprintln!("{e}");
                    return ExitCode::FAILURE;
                }
                println!("wrote {}", bmp_path.display());
            }
            if let Some(mini_path) = &opts.dump_mini_bmp {
                state.compact_mode = true;
                if let Err(e) = dump_surface_bmp(&state, mini_path) {
                    eprintln!("{e}");
                    return ExitCode::FAILURE;
                }
                println!("wrote {}", mini_path.display());
            }
            state.compact_mode = orig_compact;
            if !opts.check && !opts.json {
                return ExitCode::SUCCESS;
            }
        }

        if opts.json {
            print_json_report(&state);
        } else {
            print_check_table(&state);
        }
        return if has_headless_failure(&state) {
            ExitCode::FAILURE
        } else {
            ExitCode::SUCCESS
        };
    }

    #[cfg(windows)]
    {
        run_windows_gui(state, &opts, oracles_path.as_deref())
    }

    #[cfg(any(target_os = "linux", target_os = "freebsd"))]
    {
        if ahk_mcp_monitor_x11::session_available() {
            run_x11_gui(state, &opts, oracles_path.as_deref())
        } else {
            eprintln!("ahk-mcp-monitor: no X11 DISPLAY detected; running headless --check:");
            run_headless_fallback(state, &opts)
        }
    }

    #[cfg(all(not(windows), not(any(target_os = "linux", target_os = "freebsd"))))]
    {
        eprintln!("ahk-mcp-monitor: unsupported windowing OS; running headless --check:");
        run_headless_fallback(state, &opts)
    }
}

#[cfg(not(windows))]
fn run_headless_fallback(mut state: AppState, opts: &CliOpts) -> ExitCode {
    if !opts.no_probe {
        let specs = state.auto_probe_specs(opts.probe_lazy);
        for upd in prober::probe_all_blocking(&specs) {
            state.apply_update(upd);
        }
        if opts.smoke {
            let visible: Vec<_> = state
                .visible_server_indices()
                .into_iter()
                .map(|i| state.config.servers[i].clone())
                .collect();
            state.set_parity_results(prober::run_parity_smoke(&visible));
        }
    }
    print_check_table(&state);
    if has_headless_failure(&state) {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}

fn print_check_table(state: &AppState) {
    let tp = state.config.tool_profile.as_deref().unwrap_or("full");
    println!(
        "AHK-MCP PATCHBAY MONITOR  |  config: {}  |  toolProfile: {}",
        state.config.config_label, tp
    );
    println!(
        "Summary: OK={}  WARN={}  ERR={}  OFF={}  |  SHA-256: [{}] {}/{}{}  |  Parity: [{}]  |  DBG: {}",
        state.count_ok,
        state.count_warn,
        state.count_err,
        state.count_off,
        state.hash_state.label(),
        state.hash_matched,
        state.hash_total,
        if state.hash_mismatched > 0 {
            format!(" ({} DIFF)", state.hash_mismatched)
        } else {
            String::new()
        },
        state.parity_state.label(),
        state.active_debug_sessions,
    );
    if !state.hash_diff_line.is_empty() {
        println!("Hash Alert: {}", state.hash_diff_line);
    }
    println!("{:-<88}", "");
    for node in &state.nodes {
        match node.kind {
            NodeKind::McpServer => {
                let rtt = node
                    .rtt_ms
                    .map(|m| format!("{m}ms"))
                    .unwrap_or_else(|| String::from("--"));
                let lazy = if node.manual_only { " [LAZY]" } else { "" };
                let detail = if !node.last_error.is_empty() {
                    node.last_error.clone()
                } else {
                    format!("{} tools | {}", node.tool_count, node.target_display)
                };
                println!(
                    "[{:<7}] {:<16} {:<6} {:>7}  {}{}",
                    node.state.label(),
                    node.name,
                    node.transport_badge,
                    rtt,
                    detail,
                    lazy
                );
            }
            NodeKind::OracleBank
            | NodeKind::RustBridge
            | NodeKind::GhydraBridge
            | NodeKind::UpstreamBank => {
                println!(
                    "[{:<7}] {:<16} {:<6}          {} ({})",
                    node.state.label(),
                    node.name,
                    node.transport_badge,
                    node.subtitle,
                    node.target_display
                );
                for (oname, ost, hst, odesc) in &node.detail_rows {
                    println!(
                        "          -> [{:<4}] [SHA:{:<5}] {:<10} {}",
                        ost.label(),
                        hst.label(),
                        oname,
                        odesc
                    );
                }
            }
            NodeKind::HostBus => {}
        }
    }
    if !state.hub_hashes.is_empty() {
        println!("{:-<88}", "");
        println!("HUB BINARIES (SHA-256):");
        for hh in &state.hub_hashes {
            let short = if hh.sha256.len() > 16 {
                &hh.sha256[..16]
            } else if hh.missing {
                "MISSING"
            } else {
                &hh.sha256
            };
            let pin = match hh.pinned_ok {
                Some(true) => "MATCH",
                Some(false) => "DIFF",
                None => "FOUND",
            };
            println!("  [{:<6}] {:<24} {}", pin, hh.name, short);
        }
    }
    if !state.parity_results.is_empty() {
        println!("{:-<88}", "");
        println!("SYNTAX PARITY SMOKE (`x := 1 + 1`):");
        for pr in &state.parity_results {
            println!(
                "  [{:<4}] {:<16} {:>5}ms  {}",
                if pr.ok { "OK" } else { "DIFF" },
                pr.runtime,
                pr.rtt_ms,
                pr.detail
            );
        }
    }
}

fn print_json_report(state: &AppState) {
    let mut servers_arr = Vec::new();
    for idx in state.visible_server_indices() {
        let srv = &state.config.servers[idx];
        let rt = &state.runtimes[idx];
        let mut obj = vec![
            (String::from("name"), JsonValue::Str(srv.name.clone())),
            (
                String::from("state"),
                JsonValue::Str(String::from(rt.state.label())),
            ),
            (
                String::from("target"),
                JsonValue::Str(sanitize_display_target(srv)),
            ),
            (String::from("manualOnly"), JsonValue::Bool(rt.manual_only)),
            (
                String::from("toolCount"),
                JsonValue::Int(rt.tool_count as i64),
            ),
            (
                String::from("probeOkCount"),
                JsonValue::Int(rt.probe_ok_count as i64),
            ),
            (
                String::from("probeTotalCount"),
                JsonValue::Int(rt.probe_total_count as i64),
            ),
            (
                String::from("protocolVersion"),
                JsonValue::Str(rt.protocol_version.clone()),
            ),
        ];
        if let Some(ms) = rt.rtt_ms {
            obj.push((String::from("rttMs"), JsonValue::Int(ms as i64)));
        }
        if let Some(mn) = rt.rtt_min_ms {
            obj.push((String::from("rttMinMs"), JsonValue::Int(mn as i64)));
        }
        if let Some(mx) = rt.rtt_max_ms {
            obj.push((String::from("rttMaxMs"), JsonValue::Int(mx as i64)));
        }
        if !rt.last_error.is_empty() {
            obj.push((String::from("error"), JsonValue::Str(rt.last_error.clone())));
        }
        servers_arr.push(JsonValue::Obj(obj));
    }

    let hub_arr: Vec<JsonValue> = state
        .hub_hashes
        .iter()
        .map(|hh| {
            let mut obj = vec![
                (String::from("name"), JsonValue::Str(hh.name.clone())),
                (String::from("sha256"), JsonValue::Str(hh.sha256.clone())),
                (String::from("missing"), JsonValue::Bool(hh.missing)),
            ];
            if let Some(p) = hh.pinned_ok {
                obj.push((String::from("pinnedOk"), JsonValue::Bool(p)));
            }
            JsonValue::Obj(obj)
        })
        .collect();

    let parity_arr: Vec<JsonValue> = state
        .parity_results
        .iter()
        .map(|pr| {
            JsonValue::Obj(vec![
                (String::from("runtime"), JsonValue::Str(pr.runtime.clone())),
                (String::from("ok"), JsonValue::Bool(pr.ok)),
                (String::from("rttMs"), JsonValue::Int(pr.rtt_ms as i64)),
                (String::from("detail"), JsonValue::Str(pr.detail.clone())),
            ])
        })
        .collect();

    let mut root_fields = vec![
        (
            String::from("ok"),
            JsonValue::Bool(!has_headless_failure(state)),
        ),
        (
            String::from("toolProfile"),
            JsonValue::Str(
                state
                    .config
                    .tool_profile
                    .clone()
                    .unwrap_or_else(|| String::from("full")),
            ),
        ),
        (
            String::from("okCount"),
            JsonValue::Int(state.count_ok as i64),
        ),
        (
            String::from("warnCount"),
            JsonValue::Int(state.count_warn as i64),
        ),
        (
            String::from("errCount"),
            JsonValue::Int(state.count_err as i64),
        ),
        (
            String::from("offCount"),
            JsonValue::Int(state.count_off as i64),
        ),
        (
            String::from("hashState"),
            JsonValue::Str(String::from(state.hash_state.label())),
        ),
        (
            String::from("hashMatched"),
            JsonValue::Int(state.hash_matched as i64),
        ),
        (
            String::from("hashMismatched"),
            JsonValue::Int(state.hash_mismatched as i64),
        ),
        (
            String::from("hashTotal"),
            JsonValue::Int(state.hash_total as i64),
        ),
        (
            String::from("parityState"),
            JsonValue::Str(String::from(state.parity_state.label())),
        ),
        (
            String::from("activeDebugSessions"),
            JsonValue::Int(state.active_debug_sessions as i64),
        ),
        (String::from("servers"), JsonValue::Arr(servers_arr)),
        (String::from("hubHashes"), JsonValue::Arr(hub_arr)),
        (String::from("parityResults"), JsonValue::Arr(parity_arr)),
    ];
    if !state.hash_diff_line.is_empty() {
        root_fields.push((
            String::from("hashDiff"),
            JsonValue::Str(state.hash_diff_line.clone()),
        ));
    }
    println!("{}", to_json_string(&JsonValue::Obj(root_fields)));
}

fn build_themed_ui_url(base_url: &str, theme_slug: &str) -> String {
    let trimmed = base_url.trim_end_matches('/');
    format!("{trimmed}/?theme={theme_slug}")
}

fn find_ahk_mcp_exe(state: &AppState) -> Option<std::path::PathBuf> {
    let exe_name = if cfg!(windows) {
        "ahk-mcp.exe"
    } else {
        "ahk-mcp"
    };
    if let Ok(cur) = std::env::current_exe()
        && let Some(dir) = cur.parent()
    {
        let sibling = dir.join(exe_name);
        if sibling.is_file() {
            return Some(sibling);
        }
    }
    for srv in &state.config.servers {
        if let ahk_mcp_monitor_core::config::TransportSpec::Stdio { command, .. } = &srv.transport {
            let low = command.to_ascii_lowercase();
            if low.ends_with("ahk-mcp.exe") || low.ends_with("ahk-mcp") {
                let p = std::path::PathBuf::from(command);
                if p.is_file() {
                    return Some(p);
                }
            }
        }
        if let Some(ref_mcp) = &srv.reference_mcp {
            let low = ref_mcp.to_ascii_lowercase();
            if low.ends_with("ahk-mcp.exe") || low.ends_with("ahk-mcp") {
                let p = std::path::PathBuf::from(ref_mcp);
                if p.is_file() {
                    return Some(p);
                }
            }
        }
    }
    None
}

fn open_or_launch_live_ui<F: Fn(&str) -> bool>(state: &mut AppState, opener: F) {
    state.set_live_hub(discover::discover_live_hub());
    let theme = state.theme.name();
    let ui_url = state
        .live_hub
        .as_ref()
        .filter(|h| !h.ui_url.is_empty())
        .map(|h| build_themed_ui_url(&h.ui_url, theme));
    if let Some(url) = ui_url {
        if opener(&url) {
            state.show_toast("OPENED LIVE INSPECTOR UI");
        } else {
            state.show_toast("COULD NOT OPEN UI URL");
        }
        return;
    }

    let Some(hub_exe) = find_ahk_mcp_exe(state) else {
        state.show_toast("AHK-MCP.EXE NOT FOUND");
        return;
    };
    let mut cmd = std::process::Command::new(&hub_exe);
    cmd.args(["--co-debug", "--standalone", "--open", "--theme", theme])
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::null())
        .stderr(std::process::Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(0x0800_0000);
    }
    match cmd.spawn() {
        Ok(_) => state.show_toast("LAUNCHED LIVE INSPECTOR UI"),
        Err(_) => state.show_toast("FAILED TO LAUNCH LIVE UI"),
    }
}

#[cfg(windows)]
fn upsert_placement(placements: &mut Vec<(String, Anchor)>, entry: (String, Anchor)) {
    if let Some(pos) = placements.iter().position(|(m, _)| *m == entry.0) {
        placements[pos] = entry;
    } else {
        placements.push(entry);
    }
}

#[cfg(windows)]
fn run_windows_gui(mut state: AppState, opts: &CliOpts, oracles_path: Option<&Path>) -> ExitCode {
    use ahk_mcp_monitor_win::{
        ContextAction, Event, FloatingWindow, Key, TrayCmd, copy_to_clipboard, open_path,
        post_wake, put_the_console_away,
    };

    put_the_console_away();

    let persisted = settings_store::load();
    state.apply_persisted(&persisted);
    if opts.all && matches!(state.filter, FilterMode::Ahk) {
        state.toggle_filter();
    }
    if opts.mini {
        state.compact_mode = true;
    }
    if let Some(t) = opts.theme {
        state.theme = t;
    }
    if let Some(secs) = opts.interval_secs {
        state.auto_interval_secs = secs;
    }
    refresh_hashes(&mut state);

    let (init_w, init_h) = state.canvas_model_size();
    let mut win = match FloatingWindow::new("AHK-MCP Patchbay", init_w, init_h, state.zoom_percent)
    {
        Ok(w) => w,
        Err(e) => {
            eprintln!("failed to create floating window: {e}");
            return ExitCode::FAILURE;
        }
    };
    if !state.placements.is_empty() {
        win.restore_placement(&state.placements);
    }
    win.set_topmost(state.pinned);

    let (tx_probe, rx_probe) = mpsc::channel::<(u64, ProbeUpdate)>();
    let (tx_smoke, rx_smoke) = mpsc::channel::<Vec<ParityResult>>();
    let (tx_watch, rx_watch) = mpsc::channel::<()>();
    let wake_hwnd = win.wake_handle();
    let mut probe_gen: u64 = 0;

    let last_state_mtime = std::cell::Cell::new(settings_store::modified_time());
    let save_settings = |st: &AppState, w: &FloatingWindow| {
        let mut p = st.to_persisted();
        if let Some(entry) = w.current_placement() {
            upsert_placement(&mut p.placements, entry);
        }
        settings_store::save(&p);
        last_state_mtime.set(settings_store::modified_time());
    };

    let start_probe_all = |st: &mut AppState, pgen: &mut u64, include_lazy: bool| {
        *pgen = pgen.wrapping_add(1);
        refresh_hashes(st);
        st.mark_visible_probing(include_lazy);
        let specs = st.auto_probe_specs(include_lazy);
        prober::spawn_probe_batch_gen(*pgen, specs, tx_probe.clone(), wake_hwnd, post_wake);
    };

    let start_smoke = |st: &mut AppState| {
        st.mark_parity_running();
        st.show_toast("RUNNING SYNTAX PARITY...");
        let specs: Vec<_> = st
            .visible_server_indices()
            .into_iter()
            .map(|i| st.config.servers[i].clone())
            .collect();
        prober::spawn_parity_smoke(specs, tx_smoke.clone(), wake_hwnd, post_wake);
    };

    if !opts.no_probe {
        start_probe_all(&mut state, &mut probe_gen, opts.probe_lazy);
        if opts.smoke {
            start_smoke(&mut state);
        }
    }
    let watch_list = collect_watch_paths(&state, opts, oracles_path);
    prober::spawn_file_watcher(watch_list, tx_watch, wake_hwnd, post_wake);

    let mut last_probe = Instant::now();
    let mut tick: u32 = 0;

    let (mut last_tray_rgb, mut last_tray_tip) = tray_status_signature(&state);
    win.update_tray(last_tray_rgb, &last_tray_tip);

    let (dw, dh) = win.device_size();
    let mut surface = Surface::new(dw, dh, win.scale());
    render_frame(&mut surface, &state, tick);
    win.present(&surface);
    win.show();

    let mut pending = Vec::new();
    while let Some(ev) = win.next_event() {
        pending.clear();
        pending.push(ev);
        win.drain_pending(&mut pending);

        let mut need_redraw = false;
        let mut need_tray_sync = false;
        let mut should_quit = false;

        for event in pending.drain(..) {
            match event {
                Event::Closed => {
                    should_quit = true;
                }
                Event::Tick => {
                    tick = tick.wrapping_add(1);
                    if tick.is_multiple_of(20) {
                        if state.set_live_hub(discover::discover_live_hub()) {
                            need_redraw = true;
                        }
                        let cur_mtime = settings_store::modified_time();
                        if cur_mtime.is_some() && cur_mtime != last_state_mtime.get() {
                            last_state_mtime.set(cur_mtime);
                            let disk = settings_store::load();
                            if disk.theme != state.theme {
                                state.theme = disk.theme;
                                need_redraw = true;
                            }
                        }
                    }
                    if state.tick_toast() {
                        need_redraw = true;
                    }
                    if !opts.no_probe
                        && state.auto_interval_secs > 0
                        && !state.probing_active
                        && last_probe.elapsed() >= Duration::from_secs(state.auto_interval_secs)
                    {
                        start_probe_all(&mut state, &mut probe_gen, false);
                        last_probe = Instant::now();
                        need_tray_sync = true;
                        need_redraw = true;
                    }
                    if state.probing_active
                        || matches!(state.parity_state, ParityState::Running)
                        || state.toast_ticks > 0
                        || tick.is_multiple_of(3)
                    {
                        need_redraw = true;
                    }
                }
                Event::Wake => {
                    while let Ok((g, upd)) = rx_probe.try_recv() {
                        if g == probe_gen {
                            state.apply_update(upd);
                            need_tray_sync = true;
                            need_redraw = true;
                        }
                    }
                    while let Ok(results) = rx_smoke.try_recv() {
                        let summary = if results.is_empty() {
                            String::from("PARITY: NO BACKENDS")
                        } else {
                            let ok_cnt = results.iter().filter(|r| r.ok).count();
                            format!("PARITY: {ok_cnt}/{} OK", results.len())
                        };
                        state.set_parity_results(results);
                        state.show_toast(summary);
                        need_tray_sync = true;
                        need_redraw = true;
                    }
                    let mut saw_watch = false;
                    while rx_watch.try_recv().is_ok() {
                        saw_watch = true;
                    }
                    if saw_watch {
                        let new_cfg = discover::load_workspace_config(
                            opts.config.as_deref(),
                            opts.oracles.as_deref(),
                        );
                        state.reload_config(new_cfg);
                        refresh_hashes(&mut state);
                        state.show_toast("CONFIG RELOADED");
                        start_probe_all(&mut state, &mut probe_gen, false);
                        last_probe = Instant::now();
                        need_tray_sync = true;
                        need_redraw = true;
                    }
                }
                Event::MouseMove(mx, my) => {
                    let mx_model = mx;
                    let my_model = my;
                    let hit = hit_test(&state, mx_model, my_model);
                    let hov_node = match hit {
                        Some(HitTarget::Node(idx)) | Some(HitTarget::NodeProbe(idx)) => Some(idx),
                        _ => None,
                    };
                    win.set_cursor(cursor_for(hit));
                    if hit != state.hovered_hit
                        || hov_node != state.hovered_node
                        || state.hover_pos != Some((mx_model, my_model))
                    {
                        state.hovered_hit = hit;
                        state.hovered_node = hov_node;
                        state.hover_pos = Some((mx_model, my_model));
                        need_redraw = true;
                    }
                }
                Event::MouseLeave => {
                    win.set_cursor(CursorKind::Arrow);
                    if state.hovered_hit.is_some()
                        || state.hovered_node.is_some()
                        || state.hover_pos.is_some()
                    {
                        state.hovered_hit = None;
                        state.hovered_node = None;
                        state.hover_pos = None;
                        need_redraw = true;
                    }
                }
                Event::MouseDoubleClick(mx, my) => match hit_test(&state, mx, my) {
                    Some(HitTarget::Resize(_)) => {
                        state.step_zoom(0);
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state, &win);
                        need_redraw = true;
                    }
                    Some(HitTarget::DragBar) => {
                        state.toggle_compact();
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state, &win);
                        need_redraw = true;
                    }
                    Some(HitTarget::Node(node_idx) | HitTarget::NodeProbe(node_idx)) => {
                        if let Some(sidx) = state.nodes.get(node_idx).and_then(|n| n.server_idx) {
                            state.selected_node = Some(node_idx);
                            state.mark_single_probing(sidx);
                            let spec = state.config.servers[sidx].clone();
                            prober::spawn_probe_batch_gen(
                                probe_gen,
                                vec![spec],
                                tx_probe.clone(),
                                wake_hwnd,
                                post_wake,
                            );
                            need_tray_sync = true;
                            need_redraw = true;
                        } else if matches!(
                            state.nodes.get(node_idx).map(|n| n.kind),
                            Some(NodeKind::HostBus | NodeKind::OracleBank)
                        ) {
                            start_smoke(&mut state);
                            need_tray_sync = true;
                            need_redraw = true;
                        }
                    }
                    _ => {}
                },
                Event::MouseDown(mx, my) => {
                    if let Some(target) = hit_test(&state, mx, my) {
                        match target {
                            HitTarget::DragBar => win.begin_drag(),
                            HitTarget::Resize(edge) => win.begin_resize(edge),
                            HitTarget::CloseBtn => should_quit = true,
                            HitTarget::UiBtn => {
                                open_or_launch_live_ui(&mut state, open_path);
                                need_redraw = true;
                            }
                            HitTarget::PinBtn => {
                                state.pinned = !state.pinned;
                                win.set_topmost(state.pinned);
                                save_settings(&state, &win);
                                need_redraw = true;
                            }
                            HitTarget::FilterBtn => {
                                state.toggle_filter();
                                start_probe_all(&mut state, &mut probe_gen, false);
                                last_probe = Instant::now();
                                save_settings(&state, &win);
                                need_tray_sync = true;
                                need_redraw = true;
                            }
                            HitTarget::ProbeAllBtn => {
                                start_probe_all(&mut state, &mut probe_gen, false);
                                last_probe = Instant::now();
                                need_tray_sync = true;
                                need_redraw = true;
                            }
                            HitTarget::SmokeBtn => {
                                start_smoke(&mut state);
                                need_tray_sync = true;
                                need_redraw = true;
                            }
                            HitTarget::AutoBtn => {
                                state.cycle_auto_interval();
                                save_settings(&state, &win);
                                need_redraw = true;
                            }
                            HitTarget::ThemeBtn => {
                                state.cycle_theme();
                                save_settings(&state, &win);
                                need_redraw = true;
                            }
                            HitTarget::CompactBtn => {
                                state.toggle_compact();
                                let (cw, ch) = state.canvas_model_size();
                                win.resize_model(cw, ch, state.zoom_percent);
                                save_settings(&state, &win);
                                need_redraw = true;
                            }
                            HitTarget::CopyBtn => {
                                let diag = state.diagnostic_text_for_selected();
                                if copy_to_clipboard(&diag) {
                                    state.show_toast("COPIED DIAGNOSTICS");
                                } else {
                                    state.show_toast("CLIPBOARD FAILED");
                                }
                                need_redraw = true;
                            }
                            HitTarget::OpenBtn => {
                                if let Some(path) = state.selected_binary_path() {
                                    if open_path(&path) {
                                        state.show_toast("OPENED FOLDER");
                                    } else {
                                        state.show_toast("OPEN FAILED");
                                    }
                                } else {
                                    state.show_toast("NO LOCAL BINARY PATH");
                                }
                                need_redraw = true;
                            }
                            HitTarget::ToolsToggleBtn => {
                                toggle_selected_tools(&mut state);
                                need_redraw = true;
                            }
                            HitTarget::ToolsPrevBtn => {
                                step_tools_page(&mut state, -1);
                                need_redraw = true;
                            }
                            HitTarget::ToolsNextBtn => {
                                step_tools_page(&mut state, 1);
                                need_redraw = true;
                            }
                            HitTarget::Scrollbar => {
                                state.scroll_to_track_y(my - SHADOW_PAD);
                                need_redraw = true;
                            }
                            HitTarget::NodeProbe(node_idx) => {
                                if let Some(sidx) =
                                    state.nodes.get(node_idx).and_then(|n| n.server_idx)
                                {
                                    state.selected_node = Some(node_idx);
                                    state.tool_filter.clear();
                                    state.mark_single_probing(sidx);
                                    let spec = state.config.servers[sidx].clone();
                                    prober::spawn_probe_batch_gen(
                                        probe_gen,
                                        vec![spec],
                                        tx_probe.clone(),
                                        wake_hwnd,
                                        post_wake,
                                    );
                                    need_tray_sync = true;
                                    need_redraw = true;
                                }
                            }
                            HitTarget::Node(node_idx) => {
                                state.selected_node = Some(node_idx);
                                state.inspector_tool_page = 0;
                                state.tool_filter.clear();
                                need_redraw = true;
                            }
                        }
                    }
                }
                Event::MouseRightDown(mx, my) => match hit_test(&state, mx, my) {
                    Some(HitTarget::ThemeBtn) => {
                        if let Some(chosen) = win.show_theme_menu(state.theme) {
                            state.theme = chosen;
                            state.show_toast(format!(
                                "THEME: {}",
                                chosen.display_name().to_ascii_uppercase()
                            ));
                            save_settings(&state, &win);
                            need_redraw = true;
                        }
                    }
                    Some(HitTarget::Node(node_idx) | HitTarget::NodeProbe(node_idx)) => {
                        if let Some(sidx) = state.nodes.get(node_idx).and_then(|n| n.server_idx) {
                            state.selected_node = Some(node_idx);
                            let is_lazy = state.runtimes[sidx].manual_only;
                            if let Some(action) = win.show_server_context_menu(is_lazy) {
                                match action {
                                    ContextAction::Ping => {
                                        state.mark_single_probing(sidx);
                                        let spec = state.config.servers[sidx].clone();
                                        prober::spawn_probe_batch_gen(
                                            probe_gen,
                                            vec![spec],
                                            tx_probe.clone(),
                                            wake_hwnd,
                                            post_wake,
                                        );
                                        need_tray_sync = true;
                                    }
                                    ContextAction::Smoke => {
                                        start_smoke(&mut state);
                                        need_tray_sync = true;
                                    }
                                    ContextAction::ToggleLazy => {
                                        state.toggle_manual_only(sidx);
                                        save_settings(&state, &win);
                                    }
                                    ContextAction::Copy => {
                                        let diag = state.diagnostic_text_for_selected();
                                        if copy_to_clipboard(&diag) {
                                            state.show_toast("COPIED DIAGNOSTICS");
                                        }
                                    }
                                    ContextAction::OpenFolder => {
                                        if let Some(path) = state.selected_binary_path() {
                                            let _ = open_path(&path);
                                        }
                                    }
                                }
                            }
                            need_redraw = true;
                        }
                    }
                    _ => {}
                },
                Event::DragEnded => {
                    if let Some(entry) = win.current_placement() {
                        upsert_placement(&mut state.placements, entry);
                        save_settings(&state, &win);
                    }
                }
                Event::Resized(zp) => {
                    if state.set_zoom_percent(zp) {
                        state.show_toast(format!("SIZE: {zp}%"));
                    }
                    need_redraw = true;
                }
                Event::ResizeEnded => {
                    if let Some(entry) = win.current_placement() {
                        upsert_placement(&mut state.placements, entry);
                        save_settings(&state, &win);
                    }
                    need_redraw = true;
                }
                Event::HotkeyToggle | Event::TrayToggle => {
                    win.set_visible(!win.is_visible());
                    if win.is_visible() {
                        need_redraw = true;
                    }
                }
                Event::TrayMenu => {
                    if let Some(cmd) = win.show_tray_menu(state.compact_mode, state.theme) {
                        match cmd {
                            TrayCmd::ToggleVisible => {
                                win.set_visible(!win.is_visible());
                                need_redraw = true;
                            }
                            TrayCmd::ToggleCompact => {
                                state.toggle_compact();
                                let (cw, ch) = state.canvas_model_size();
                                win.resize_model(cw, ch, state.zoom_percent);
                                if !win.is_visible() {
                                    win.set_visible(true);
                                }
                                save_settings(&state, &win);
                                need_redraw = true;
                            }
                            TrayCmd::ProbeAll => {
                                start_probe_all(&mut state, &mut probe_gen, false);
                                last_probe = Instant::now();
                                need_tray_sync = true;
                                need_redraw = true;
                            }
                            TrayCmd::SmokeParity => {
                                start_smoke(&mut state);
                                need_tray_sync = true;
                                need_redraw = true;
                            }
                            TrayCmd::SaveSnapshot => {
                                match save_gui_snapshot(&state) {
                                    Ok(_) => state.show_toast("SAVED SNAPSHOT BMP"),
                                    Err(_) => state.show_toast("SNAPSHOT FAILED"),
                                }
                                need_redraw = true;
                            }
                            TrayCmd::SetTheme(t) => {
                                state.theme = t;
                                state.show_toast(format!(
                                    "THEME: {}",
                                    t.display_name().to_ascii_uppercase()
                                ));
                                save_settings(&state, &win);
                                need_redraw = true;
                            }
                            TrayCmd::Exit => should_quit = true,
                        }
                    }
                }
                Event::Wheel(notches) => {
                    if !state.compact_mode {
                        state.scroll_by(notches * 36);
                        need_redraw = true;
                    }
                }
                Event::AltWheel(notches) => {
                    state.adjust_opacity(notches);
                    save_settings(&state, &win);
                    need_redraw = true;
                }
                Event::Key(key) => match key {
                    Key::Escape => {
                        if state.inspector_tools_mode {
                            if !state.tool_filter.is_empty() {
                                state.tool_filter.clear();
                                state.inspector_tool_page = 0;
                            } else {
                                state.inspector_tools_mode = false;
                            }
                            need_redraw = true;
                        } else {
                            should_quit = true;
                        }
                    }
                    Key::Backspace if state.inspector_tools_mode => {
                        if !state.tool_filter.is_empty() {
                            state.tool_filter.pop();
                            state.inspector_tool_page = 0;
                            need_redraw = true;
                        }
                    }
                    Key::Left if state.inspector_tools_mode => {
                        step_tools_page(&mut state, -1);
                        need_redraw = true;
                    }
                    Key::Right if state.inspector_tools_mode => {
                        step_tools_page(&mut state, 1);
                        need_redraw = true;
                    }
                    Key::Char(c)
                        if state.inspector_tools_mode
                            && (c.is_ascii_alphanumeric()
                                || matches!(c, '_' | '-' | ':' | '.' | '/' | ' ')) =>
                    {
                        if state.tool_filter.len() < 32 {
                            state.tool_filter.push(c);
                            state.inspector_tool_page = 0;
                            need_redraw = true;
                        }
                    }
                    Key::Enter if !state.inspector_tools_mode => {
                        let sel = state.selected_node.or(state.hovered_node).unwrap_or(0);
                        if let Some(sidx) = state.nodes.get(sel).and_then(|n| n.server_idx) {
                            state.mark_single_probing(sidx);
                            let spec = state.config.servers[sidx].clone();
                            prober::spawn_probe_batch_gen(
                                probe_gen,
                                vec![spec],
                                tx_probe.clone(),
                                wake_hwnd,
                                post_wake,
                            );
                            need_tray_sync = true;
                            need_redraw = true;
                        } else if matches!(
                            state.nodes.get(sel).map(|n| n.kind),
                            Some(NodeKind::HostBus | NodeKind::OracleBank)
                        ) {
                            start_smoke(&mut state);
                            need_tray_sync = true;
                            need_redraw = true;
                        }
                    }
                    Key::PageUp => {
                        if !state.compact_mode {
                            state.scroll_by(-150);
                            need_redraw = true;
                        }
                    }
                    Key::PageDown => {
                        if !state.compact_mode {
                            state.scroll_by(150);
                            need_redraw = true;
                        }
                    }
                    Key::Home => {
                        if !state.compact_mode && state.max_scroll_y > 0 {
                            state.scroll_by(-state.max_scroll_y);
                            need_redraw = true;
                        }
                    }
                    Key::End => {
                        if !state.compact_mode && state.max_scroll_y > 0 {
                            state.scroll_by(state.max_scroll_y);
                            need_redraw = true;
                        }
                    }
                    Key::Refresh | Key::Char('r') | Key::Char('R') => {
                        start_probe_all(&mut state, &mut probe_gen, false);
                        last_probe = Instant::now();
                        need_tray_sync = true;
                        need_redraw = true;
                    }
                    Key::Char('s') | Key::Char('S') => {
                        start_smoke(&mut state);
                        need_tray_sync = true;
                        need_redraw = true;
                    }
                    Key::Char('f') | Key::Char('F') => {
                        state.toggle_filter();
                        start_probe_all(&mut state, &mut probe_gen, false);
                        last_probe = Instant::now();
                        save_settings(&state, &win);
                        need_tray_sync = true;
                        need_redraw = true;
                    }
                    Key::Char('t') => {
                        state.cycle_theme();
                        save_settings(&state, &win);
                        need_redraw = true;
                    }
                    Key::Char('T') => {
                        state.cycle_theme_prev();
                        save_settings(&state, &win);
                        need_redraw = true;
                    }
                    Key::Char('m') | Key::Char('M') => {
                        state.toggle_compact();
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state, &win);
                        need_redraw = true;
                    }
                    Key::Char('a') | Key::Char('A') => {
                        state.cycle_auto_interval();
                        save_settings(&state, &win);
                        need_redraw = true;
                    }
                    Key::Char('p') | Key::Char('P') => {
                        state.pinned = !state.pinned;
                        win.set_topmost(state.pinned);
                        save_settings(&state, &win);
                        need_redraw = true;
                    }
                    Key::Char('l') | Key::Char('L') => {
                        let sel = state.selected_node.or(state.hovered_node).unwrap_or(0);
                        if let Some(sidx) = state.nodes.get(sel).and_then(|n| n.server_idx) {
                            state.toggle_manual_only(sidx);
                            save_settings(&state, &win);
                            need_redraw = true;
                        }
                    }
                    Key::Char('o') | Key::Char('O') => {
                        if let Some(path) = state.selected_binary_path()
                            && open_path(&path)
                        {
                            state.show_toast("OPENED FOLDER");
                        }
                        need_redraw = true;
                    }
                    Key::Char('u') | Key::Char('U') => {
                        open_or_launch_live_ui(&mut state, open_path);
                        need_redraw = true;
                    }
                    Key::CtrlC => {
                        let diag = state.diagnostic_text_for_selected();
                        if copy_to_clipboard(&diag) {
                            state.show_toast("COPIED DIAGNOSTICS");
                            need_redraw = true;
                        }
                    }
                    Key::CtrlS => {
                        match save_gui_snapshot(&state) {
                            Ok(_) => state.show_toast("SAVED SNAPSHOT BMP"),
                            Err(_) => state.show_toast("SNAPSHOT FAILED"),
                        }
                        need_redraw = true;
                    }
                    Key::ZoomIn => {
                        state.step_zoom(1);
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state, &win);
                        need_redraw = true;
                    }
                    Key::ZoomOut => {
                        state.step_zoom(-1);
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state, &win);
                        need_redraw = true;
                    }
                    Key::ZoomReset => {
                        state.step_zoom(0);
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state, &win);
                        need_redraw = true;
                    }
                    Key::Tab => {
                        toggle_selected_tools(&mut state);
                        need_redraw = true;
                    }
                    Key::Up if !state.nodes.is_empty() => {
                        let cur = state.selected_node.unwrap_or(0);
                        let next = if cur == 0 {
                            state.nodes.len() - 1
                        } else {
                            cur - 1
                        };
                        state.selected_node = Some(next);
                        state.inspector_tool_page = 0;
                        state.tool_filter.clear();
                        state.ensure_selected_visible();
                        need_redraw = true;
                    }
                    Key::Down if !state.nodes.is_empty() => {
                        let cur = state.selected_node.unwrap_or(0);
                        let next = (cur + 1) % state.nodes.len();
                        state.selected_node = Some(next);
                        state.inspector_tool_page = 0;
                        state.tool_filter.clear();
                        state.ensure_selected_visible();
                        need_redraw = true;
                    }
                    _ => {}
                },
            }
        }

        if should_quit {
            save_settings(&state, &win);
            break;
        }
        if need_tray_sync || need_redraw {
            while let Ok((g, upd)) = rx_probe.try_recv() {
                if g == probe_gen {
                    state.apply_update(upd);
                    need_tray_sync = true;
                }
            }
            if need_tray_sync {
                let (rgb, tip) = tray_status_signature(&state);
                if rgb != last_tray_rgb || tip != last_tray_tip {
                    win.update_tray(rgb, &tip);
                    last_tray_rgb = rgb;
                    last_tray_tip = tip;
                }
            }
        }
        if need_redraw {
            let (ndw, ndh) = win.device_size();
            let nscale = win.scale();
            if surface.width != ndw || surface.height != ndh || surface.scale != nscale {
                surface.resize(ndw, ndh, nscale);
            }
            render_frame(&mut surface, &state, tick);
            win.present(&surface);
        }
    }

    ExitCode::SUCCESS
}

#[cfg(any(target_os = "linux", target_os = "freebsd"))]
fn unix_copy_clipboard(text: &str) -> bool {
    use std::io::Write;
    use std::process::{Command, Stdio};

    for (cmd, args) in [
        ("wl-copy", &[][..]),
        ("xclip", &["-selection", "clipboard"][..]),
        ("xsel", &["--clipboard", "--input"][..]),
    ] {
        if let Ok(mut child) = Command::new(cmd).args(args).stdin(Stdio::piped()).spawn() {
            if let Some(mut stdin) = child.stdin.take() {
                let _ = stdin.write_all(text.as_bytes());
            }
            if let Ok(st) = child.wait()
                && st.success()
            {
                return true;
            }
        }
    }
    false
}

#[cfg(any(target_os = "linux", target_os = "freebsd"))]
fn unix_open_path(path_str: &str) -> bool {
    let p = Path::new(path_str);
    let folder = p.parent().unwrap_or(p);
    std::process::Command::new("xdg-open")
        .arg(folder)
        .spawn()
        .is_ok()
}

#[cfg(any(target_os = "linux", target_os = "freebsd"))]
fn run_x11_gui(mut state: AppState, opts: &CliOpts, oracles_path: Option<&Path>) -> ExitCode {
    use ahk_mcp_monitor_x11::{Event, FloatingWindow, Key, post_wake};

    let persisted = settings_store::load();
    state.apply_persisted(&persisted);
    if opts.all && matches!(state.filter, FilterMode::Ahk) {
        state.toggle_filter();
    }
    if opts.mini {
        state.compact_mode = true;
    }
    if let Some(t) = opts.theme {
        state.theme = t;
    }
    if let Some(secs) = opts.interval_secs {
        state.auto_interval_secs = secs;
    }
    refresh_hashes(&mut state);

    let (init_w, init_h) = state.canvas_model_size();
    let mut win = match FloatingWindow::new("AHK-MCP Patchbay", init_w, init_h, state.zoom_percent)
    {
        Ok(w) => w,
        Err(e) => {
            eprintln!("X11 window init failed ({e}); running headless --check:");
            return run_headless_fallback(state, opts);
        }
    };
    win.set_topmost(state.pinned);

    let (tx_probe, rx_probe) = mpsc::channel::<(u64, ProbeUpdate)>();
    let (tx_smoke, rx_smoke) = mpsc::channel::<Vec<ParityResult>>();
    let (tx_watch, rx_watch) = mpsc::channel::<()>();
    let wake_fd = win.wake_handle();
    let mut probe_gen: u64 = 0;

    let last_state_mtime = std::cell::Cell::new(settings_store::modified_time());
    let save_settings = |st: &AppState| {
        settings_store::save(&st.to_persisted());
        last_state_mtime.set(settings_store::modified_time());
    };

    let start_probe_all = |st: &mut AppState, pgen: &mut u64, include_lazy: bool| {
        *pgen = pgen.wrapping_add(1);
        refresh_hashes(st);
        st.mark_visible_probing(include_lazy);
        let specs = st.auto_probe_specs(include_lazy);
        prober::spawn_probe_batch_gen(*pgen, specs, tx_probe.clone(), wake_fd, post_wake);
    };

    let start_smoke = |st: &mut AppState| {
        st.mark_parity_running();
        st.show_toast("RUNNING SYNTAX PARITY...");
        let specs: Vec<_> = st
            .visible_server_indices()
            .into_iter()
            .map(|i| st.config.servers[i].clone())
            .collect();
        prober::spawn_parity_smoke(specs, tx_smoke.clone(), wake_fd, post_wake);
    };

    if !opts.no_probe {
        start_probe_all(&mut state, &mut probe_gen, opts.probe_lazy);
        if opts.smoke {
            start_smoke(&mut state);
        }
    }
    let watch_list = collect_watch_paths(&state, opts, oracles_path);
    prober::spawn_file_watcher(watch_list, tx_watch, wake_fd, post_wake);

    let mut last_probe = Instant::now();
    let mut tick: u32 = 0;

    let (dw, dh) = win.device_size();
    let mut surface = Surface::new(dw, dh, win.scale());
    render_frame(&mut surface, &state, tick);
    win.present(&surface, palette(state.theme).well_bg & 0x00FF_FFFF);
    win.show();

    let mut pending = Vec::new();
    while let Some(ev) = win.next_event() {
        pending.clear();
        pending.push(ev);
        win.drain_pending(&mut pending);

        let mut need_redraw = false;
        let mut should_quit = false;

        for event in pending.drain(..) {
            match event {
                Event::Closed => should_quit = true,
                Event::Tick => {
                    tick = tick.wrapping_add(1);
                    if tick.is_multiple_of(20) {
                        if state.set_live_hub(discover::discover_live_hub()) {
                            need_redraw = true;
                        }
                        let cur_mtime = settings_store::modified_time();
                        if cur_mtime.is_some() && cur_mtime != last_state_mtime.get() {
                            last_state_mtime.set(cur_mtime);
                            let disk = settings_store::load();
                            if disk.theme != state.theme {
                                state.theme = disk.theme;
                                need_redraw = true;
                            }
                        }
                    }
                    if state.tick_toast() {
                        need_redraw = true;
                    }
                    if !opts.no_probe
                        && state.auto_interval_secs > 0
                        && !state.probing_active
                        && last_probe.elapsed() >= Duration::from_secs(state.auto_interval_secs)
                    {
                        start_probe_all(&mut state, &mut probe_gen, false);
                        last_probe = Instant::now();
                        need_redraw = true;
                    }
                    if state.probing_active
                        || matches!(state.parity_state, ParityState::Running)
                        || state.toast_ticks > 0
                        || state.alert_flash_ticks > 0
                        || tick.is_multiple_of(3)
                    {
                        need_redraw = true;
                    }
                }
                Event::Wake => {
                    while let Ok((g, upd)) = rx_probe.try_recv() {
                        if g == probe_gen {
                            state.apply_update(upd);
                            need_redraw = true;
                        }
                    }
                    while let Ok(results) = rx_smoke.try_recv() {
                        let ok_cnt = results.iter().filter(|r| r.ok).count();
                        let total = results.len();
                        state.set_parity_results(results);
                        state.show_toast(if total == 0 {
                            String::from("PARITY: NO BACKENDS")
                        } else {
                            format!("PARITY: {ok_cnt}/{total} OK")
                        });
                        need_redraw = true;
                    }
                    let mut saw_watch = false;
                    while rx_watch.try_recv().is_ok() {
                        saw_watch = true;
                    }
                    if saw_watch {
                        let new_cfg = discover::load_workspace_config(
                            opts.config.as_deref(),
                            opts.oracles.as_deref(),
                        );
                        state.reload_config(new_cfg);
                        refresh_hashes(&mut state);
                        state.show_toast("CONFIG RELOADED");
                        start_probe_all(&mut state, &mut probe_gen, false);
                        last_probe = Instant::now();
                        need_redraw = true;
                    }
                }
                Event::MouseMove(mx, my) => {
                    let hit = hit_test(&state, mx, my);
                    let hov_node = match hit {
                        Some(HitTarget::Node(idx)) | Some(HitTarget::NodeProbe(idx)) => Some(idx),
                        _ => None,
                    };
                    win.set_cursor(cursor_for(hit));
                    if hit != state.hovered_hit
                        || hov_node != state.hovered_node
                        || state.hover_pos != Some((mx, my))
                    {
                        state.hovered_hit = hit;
                        state.hovered_node = hov_node;
                        state.hover_pos = Some((mx, my));
                        need_redraw = true;
                    }
                }
                Event::MouseLeave => {
                    win.set_cursor(CursorKind::Arrow);
                    if state.hovered_hit.is_some()
                        || state.hovered_node.is_some()
                        || state.hover_pos.is_some()
                    {
                        state.hovered_hit = None;
                        state.hovered_node = None;
                        state.hover_pos = None;
                        need_redraw = true;
                    }
                }
                Event::MouseDoubleClick(mx, my) => match hit_test(&state, mx, my) {
                    Some(HitTarget::Resize(_)) => {
                        state.step_zoom(0);
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Some(HitTarget::DragBar) => {
                        state.toggle_compact();
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Some(HitTarget::Node(node_idx) | HitTarget::NodeProbe(node_idx)) => {
                        if let Some(sidx) = state.nodes.get(node_idx).and_then(|n| n.server_idx) {
                            state.selected_node = Some(node_idx);
                            state.mark_single_probing(sidx);
                            let spec = state.config.servers[sidx].clone();
                            prober::spawn_probe_batch_gen(
                                probe_gen,
                                vec![spec],
                                tx_probe.clone(),
                                wake_fd,
                                post_wake,
                            );
                            need_redraw = true;
                        } else if matches!(
                            state.nodes.get(node_idx).map(|n| n.kind),
                            Some(NodeKind::HostBus | NodeKind::OracleBank)
                        ) {
                            start_smoke(&mut state);
                            need_redraw = true;
                        }
                    }
                    _ => {}
                },
                Event::MouseDown(mx, my) => {
                    if let Some(target) = hit_test(&state, mx, my) {
                        match target {
                            HitTarget::DragBar => win.begin_drag(),
                            HitTarget::Resize(edge) => win.begin_resize(edge),
                            HitTarget::CloseBtn => should_quit = true,
                            HitTarget::UiBtn => {
                                open_or_launch_live_ui(&mut state, unix_open_path);
                                need_redraw = true;
                            }
                            HitTarget::PinBtn => {
                                state.pinned = !state.pinned;
                                win.set_topmost(state.pinned);
                                save_settings(&state);
                                need_redraw = true;
                            }
                            HitTarget::FilterBtn => {
                                state.toggle_filter();
                                start_probe_all(&mut state, &mut probe_gen, false);
                                last_probe = Instant::now();
                                save_settings(&state);
                                need_redraw = true;
                            }
                            HitTarget::ProbeAllBtn => {
                                start_probe_all(&mut state, &mut probe_gen, false);
                                last_probe = Instant::now();
                                need_redraw = true;
                            }
                            HitTarget::SmokeBtn => {
                                start_smoke(&mut state);
                                need_redraw = true;
                            }
                            HitTarget::AutoBtn => {
                                state.cycle_auto_interval();
                                save_settings(&state);
                                need_redraw = true;
                            }
                            HitTarget::ThemeBtn => {
                                state.cycle_theme();
                                save_settings(&state);
                                need_redraw = true;
                            }
                            HitTarget::CompactBtn => {
                                state.toggle_compact();
                                let (cw, ch) = state.canvas_model_size();
                                win.resize_model(cw, ch, state.zoom_percent);
                                save_settings(&state);
                                need_redraw = true;
                            }
                            HitTarget::CopyBtn => {
                                let diag = state.diagnostic_text_for_selected();
                                if unix_copy_clipboard(&diag) {
                                    state.show_toast("COPIED DIAGNOSTICS");
                                } else {
                                    state.show_toast("INSTALL XCLIP OR WL-COPY");
                                }
                                need_redraw = true;
                            }
                            HitTarget::OpenBtn => {
                                if let Some(path) = state.selected_binary_path()
                                    && unix_open_path(&path)
                                {
                                    state.show_toast("OPENED FOLDER");
                                }
                                need_redraw = true;
                            }
                            HitTarget::ToolsToggleBtn => {
                                toggle_selected_tools(&mut state);
                                need_redraw = true;
                            }
                            HitTarget::ToolsPrevBtn => {
                                step_tools_page(&mut state, -1);
                                need_redraw = true;
                            }
                            HitTarget::ToolsNextBtn => {
                                step_tools_page(&mut state, 1);
                                need_redraw = true;
                            }
                            HitTarget::Scrollbar => {
                                state.scroll_to_track_y(my - SHADOW_PAD);
                                need_redraw = true;
                            }
                            HitTarget::NodeProbe(node_idx) => {
                                if let Some(sidx) =
                                    state.nodes.get(node_idx).and_then(|n| n.server_idx)
                                {
                                    state.selected_node = Some(node_idx);
                                    state.tool_filter.clear();
                                    state.mark_single_probing(sidx);
                                    let spec = state.config.servers[sidx].clone();
                                    prober::spawn_probe_batch_gen(
                                        probe_gen,
                                        vec![spec],
                                        tx_probe.clone(),
                                        wake_fd,
                                        post_wake,
                                    );
                                    need_redraw = true;
                                }
                            }
                            HitTarget::Node(node_idx) => {
                                state.selected_node = Some(node_idx);
                                state.inspector_tool_page = 0;
                                state.tool_filter.clear();
                                need_redraw = true;
                            }
                        }
                    }
                }
                Event::MouseRightDown(mx, my) => match hit_test(&state, mx, my) {
                    Some(HitTarget::ThemeBtn) => {
                        state.cycle_theme_prev();
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Some(HitTarget::Node(node_idx) | HitTarget::NodeProbe(node_idx)) => {
                        if let Some(sidx) = state.nodes.get(node_idx).and_then(|n| n.server_idx) {
                            state.selected_node = Some(node_idx);
                            state.toggle_manual_only(sidx);
                            save_settings(&state);
                            need_redraw = true;
                        }
                    }
                    _ => {}
                },
                Event::Resized(zp) => {
                    if state.set_zoom_percent(zp) {
                        state.show_toast(format!("SIZE: {zp}%"));
                    }
                    need_redraw = true;
                }
                Event::ResizeEnded => {
                    save_settings(&state);
                    need_redraw = true;
                }
                Event::Wheel(notches) => {
                    if !state.compact_mode {
                        state.scroll_by(notches * 36);
                        need_redraw = true;
                    }
                }
                Event::AltWheel(notches) => {
                    state.adjust_opacity(notches);
                    save_settings(&state);
                    need_redraw = true;
                }
                Event::Key(key) => match key {
                    Key::Escape => {
                        if state.inspector_tools_mode {
                            if !state.tool_filter.is_empty() {
                                state.tool_filter.clear();
                                state.inspector_tool_page = 0;
                            } else {
                                state.inspector_tools_mode = false;
                            }
                            need_redraw = true;
                        } else {
                            should_quit = true;
                        }
                    }
                    Key::Backspace if state.inspector_tools_mode => {
                        if !state.tool_filter.is_empty() {
                            state.tool_filter.pop();
                            state.inspector_tool_page = 0;
                            need_redraw = true;
                        }
                    }
                    Key::Left if state.inspector_tools_mode => {
                        step_tools_page(&mut state, -1);
                        need_redraw = true;
                    }
                    Key::Right if state.inspector_tools_mode => {
                        step_tools_page(&mut state, 1);
                        need_redraw = true;
                    }
                    Key::Char(c)
                        if state.inspector_tools_mode
                            && (c.is_ascii_alphanumeric()
                                || matches!(c, '_' | '-' | ':' | '.' | '/' | ' ')) =>
                    {
                        if state.tool_filter.len() < 32 {
                            state.tool_filter.push(c);
                            state.inspector_tool_page = 0;
                            need_redraw = true;
                        }
                    }
                    Key::Enter if !state.inspector_tools_mode => {
                        let sel = state.selected_node.or(state.hovered_node).unwrap_or(0);
                        if let Some(sidx) = state.nodes.get(sel).and_then(|n| n.server_idx) {
                            state.mark_single_probing(sidx);
                            let spec = state.config.servers[sidx].clone();
                            prober::spawn_probe_batch_gen(
                                probe_gen,
                                vec![spec],
                                tx_probe.clone(),
                                wake_fd,
                                post_wake,
                            );
                            need_redraw = true;
                        } else if matches!(
                            state.nodes.get(sel).map(|n| n.kind),
                            Some(NodeKind::HostBus | NodeKind::OracleBank)
                        ) {
                            start_smoke(&mut state);
                            need_redraw = true;
                        }
                    }
                    Key::PageUp => {
                        if !state.compact_mode {
                            state.scroll_by(-150);
                            need_redraw = true;
                        }
                    }
                    Key::PageDown => {
                        if !state.compact_mode {
                            state.scroll_by(150);
                            need_redraw = true;
                        }
                    }
                    Key::Home => {
                        if !state.compact_mode && state.max_scroll_y > 0 {
                            state.scroll_by(-state.max_scroll_y);
                            need_redraw = true;
                        }
                    }
                    Key::End => {
                        if !state.compact_mode && state.max_scroll_y > 0 {
                            state.scroll_by(state.max_scroll_y);
                            need_redraw = true;
                        }
                    }
                    Key::Refresh | Key::Char('r') | Key::Char('R') => {
                        start_probe_all(&mut state, &mut probe_gen, false);
                        last_probe = Instant::now();
                        need_redraw = true;
                    }
                    Key::Char('s') | Key::Char('S') => {
                        start_smoke(&mut state);
                        need_redraw = true;
                    }
                    Key::Char('f') | Key::Char('F') => {
                        state.toggle_filter();
                        start_probe_all(&mut state, &mut probe_gen, false);
                        last_probe = Instant::now();
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Key::Char('t') => {
                        state.cycle_theme();
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Key::Char('T') => {
                        state.cycle_theme_prev();
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Key::Char('m') | Key::Char('M') => {
                        state.toggle_compact();
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Key::Char('a') | Key::Char('A') => {
                        state.cycle_auto_interval();
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Key::Char('p') | Key::Char('P') => {
                        state.pinned = !state.pinned;
                        win.set_topmost(state.pinned);
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Key::Char('l') | Key::Char('L') => {
                        let sel = state.selected_node.or(state.hovered_node).unwrap_or(0);
                        if let Some(sidx) = state.nodes.get(sel).and_then(|n| n.server_idx) {
                            state.toggle_manual_only(sidx);
                            save_settings(&state);
                            need_redraw = true;
                        }
                    }
                    Key::Char('o') | Key::Char('O') => {
                        if let Some(path) = state.selected_binary_path()
                            && unix_open_path(&path)
                        {
                            state.show_toast("OPENED FOLDER");
                        }
                        need_redraw = true;
                    }
                    Key::Char('u') | Key::Char('U') => {
                        open_or_launch_live_ui(&mut state, unix_open_path);
                        need_redraw = true;
                    }
                    Key::CtrlC => {
                        let diag = state.diagnostic_text_for_selected();
                        if unix_copy_clipboard(&diag) {
                            state.show_toast("COPIED DIAGNOSTICS");
                            need_redraw = true;
                        }
                    }
                    Key::CtrlS => {
                        match save_gui_snapshot(&state) {
                            Ok(_) => state.show_toast("SAVED SNAPSHOT BMP"),
                            Err(_) => state.show_toast("SNAPSHOT FAILED"),
                        }
                        need_redraw = true;
                    }
                    Key::ZoomIn => {
                        state.step_zoom(1);
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Key::ZoomOut => {
                        state.step_zoom(-1);
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Key::ZoomReset => {
                        state.step_zoom(0);
                        let (cw, ch) = state.canvas_model_size();
                        win.resize_model(cw, ch, state.zoom_percent);
                        save_settings(&state);
                        need_redraw = true;
                    }
                    Key::Tab => {
                        toggle_selected_tools(&mut state);
                        need_redraw = true;
                    }
                    Key::Up => {
                        if !state.nodes.is_empty() {
                            let cur = state.selected_node.unwrap_or(0);
                            let next = if cur == 0 {
                                state.nodes.len() - 1
                            } else {
                                cur - 1
                            };
                            state.selected_node = Some(next);
                            state.inspector_tool_page = 0;
                            state.tool_filter.clear();
                            state.ensure_selected_visible();
                            need_redraw = true;
                        }
                    }
                    Key::Down if !state.nodes.is_empty() => {
                        let cur = state.selected_node.unwrap_or(0);
                        let next = (cur + 1) % state.nodes.len();
                        state.selected_node = Some(next);
                        state.inspector_tool_page = 0;
                        state.tool_filter.clear();
                        state.ensure_selected_visible();
                        need_redraw = true;
                    }
                    _ => {}
                },
            }
        }

        if should_quit {
            save_settings(&state);
            break;
        }
        if need_redraw {
            while let Ok((g, upd)) = rx_probe.try_recv() {
                if g == probe_gen {
                    state.apply_update(upd);
                }
            }
            let (ndw, ndh) = win.device_size();
            let nscale = win.scale();
            if surface.width != ndw || surface.height != ndh || surface.scale != nscale {
                surface.resize(ndw, ndh, nscale);
            }
            render_frame(&mut surface, &state, tick);
            win.present(&surface, palette(state.theme).well_bg & 0x00FF_FFFF);
        }
    }

    ExitCode::SUCCESS
}
