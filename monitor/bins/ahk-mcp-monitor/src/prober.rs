// SPDX-License-Identifier: Apache-2.0

//! Live parallel MCP prober (Stdio with Windows Job Object + `CREATE_NO_WINDOW`,
//! Streamable HTTP via WinHTTP/TCP, and newline JSON-RPC over TCP).

use std::fs::{self, File};
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{SocketAddr, TcpStream, ToSocketAddrs};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::mpsc::{self, Sender};
use std::thread;
use std::time::{Duration, Instant, SystemTime};

use ahk_mcp_monitor_core::config::{LoadedConfig, OracleConfigEntry, ServerSpec, TransportSpec};
use ahk_mcp_monitor_core::mcp::{
    self, AhkMcpTelemetry, extract_init_reply, extract_tool_names, parse_ahk_version_reply,
    parse_debug_sessions_reply, parse_ghydra_status_reply, parse_rpc_response,
    parse_smoke_check_reply, parse_sse_json_payload, parse_upstream_list_reply,
};
use ahk_mcp_monitor_core::model::{
    HubBinaryHash, LocalHashCheck, ParityResult, ProbeUpdate, SemaphoreState,
};
use ahk_mcp_monitor_core::sha256::{Sha256, to_hex};

/// Compute SHA-256 digests of configured oracle binaries on disk and compare against `oracles.json`.
pub fn verify_oracle_hashes(oracles: &[OracleConfigEntry]) -> Vec<LocalHashCheck> {
    let mut out = Vec::with_capacity(oracles.len());
    let mut buf = [0u8; 64 * 1024];
    for entry in oracles {
        if entry.path.is_empty() {
            continue;
        }
        let expected = entry.sha256.trim().to_ascii_lowercase();
        let Ok(mut file) = File::open(&entry.path) else {
            out.push(LocalHashCheck {
                name: entry.name.clone(),
                matched: false,
                missing: true,
                actual_sha256: String::new(),
                expected_sha256: expected,
            });
            continue;
        };
        let mut hasher = Sha256::new();
        let mut read_err = false;
        loop {
            match file.read(&mut buf) {
                Ok(0) => break,
                Ok(n) => hasher.update(&buf[..n]),
                Err(_) => {
                    read_err = true;
                    break;
                }
            }
        }
        if read_err {
            out.push(LocalHashCheck {
                name: entry.name.clone(),
                matched: false,
                missing: true,
                actual_sha256: String::new(),
                expected_sha256: expected,
            });
            continue;
        }
        let actual = to_hex(&hasher.finalize());
        let matched = !expected.is_empty() && actual == expected;
        out.push(LocalHashCheck {
            name: entry.name.clone(),
            matched,
            missing: false,
            actual_sha256: actual,
            expected_sha256: expected,
        });
    }
    out
}

fn hash_file_path(path: &Path) -> Option<String> {
    let mut file = File::open(path).ok()?;
    let mut hasher = Sha256::new();
    let mut buf = [0u8; 64 * 1024];
    loop {
        match file.read(&mut buf) {
            Ok(0) => break,
            Ok(n) => hasher.update(&buf[..n]),
            Err(_) => return None,
        }
    }
    Some(to_hex(&hasher.finalize()))
}

/// Hash core hub/agent/rust-ahk executables and DLLs on disk.
pub fn verify_hub_binaries(cfg: &LoadedConfig, exe_dir: Option<&Path>) -> Vec<HubBinaryHash> {
    let mut targets: Vec<(String, PathBuf)> = Vec::new();
    if let Some(dir) = exe_dir {
        for name in [
            "ahk-mcp.exe",
            "ahk-mcp-agent-x64.dll",
            "ahk-mcp-agent-x86.dll",
        ] {
            targets.push((String::from(name), dir.join(name)));
        }
    }
    if let Some(ra) = &cfg.rust_ahk_path
        && !ra.is_empty()
    {
        targets.push((String::from("ahk.exe"), PathBuf::from(ra)));
    }
    let mut out = Vec::with_capacity(targets.len());
    for (name, path) in targets {
        match hash_file_path(&path) {
            Some(sha) => out.push(HubBinaryHash {
                name,
                sha256: sha,
                missing: false,
                pinned_ok: None,
            }),
            None => out.push(HubBinaryHash {
                name,
                sha256: String::new(),
                missing: true,
                pinned_ok: None,
            }),
        }
    }
    out
}

/// Run a safe syntax-check parity smoke test (`x := 1 + 1`) across AHK MCP runtimes.
pub fn run_parity_smoke(specs: &[ServerSpec]) -> Vec<ParityResult> {
    let mut handles = Vec::new();
    for spec in specs {
        if spec.disabled {
            continue;
        }
        let low = spec.name.to_ascii_lowercase();
        if low == "ahk-mcp" || low == "ahk-rust" || low == "ahk-headless" {
            let s = spec.clone();
            handles.push(thread::spawn(move || smoke_one(&s)));
        }
    }
    let mut results = Vec::new();
    for h in handles {
        if let Ok(mut part) = h.join() {
            results.append(&mut part);
        }
    }
    results
}

pub fn spawn_parity_smoke(
    specs: Vec<ServerSpec>,
    tx: Sender<Vec<ParityResult>>,
    wake_handle: usize,
    wake_fn: fn(usize),
) {
    thread::spawn(move || {
        let res = run_parity_smoke(&specs);
        let _ = tx.send(res);
        wake_fn(wake_handle);
    });
}

fn smoke_one(spec: &ServerSpec) -> Vec<ParityResult> {
    let TransportSpec::Stdio {
        command,
        args,
        env,
        cwd,
    } = &spec.transport
    else {
        return Vec::new();
    };

    let mut cmd = build_stdio_command(command, args);
    cmd.stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::null());
    for (k, v) in env {
        cmd.env(k, v);
    }
    if let Some(dir) = cwd
        && !dir.is_empty()
    {
        cmd.current_dir(dir);
    }
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(0x0800_0000);
    }

    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            return vec![ParityResult {
                runtime: spec.name.clone(),
                ok: false,
                rtt_ms: 0,
                detail: format!("spawn: {e}"),
            }];
        }
    };
    #[cfg(windows)]
    let _job = win_job::ScopedJob::attach(&child);

    let Some(mut stdin) = child.stdin.take() else {
        cleanup_child(&mut child);
        return Vec::new();
    };
    let Some(stdout) = child.stdout.take() else {
        cleanup_child(&mut child);
        return Vec::new();
    };

    let (line_tx, line_rx) = mpsc::channel::<String>();
    thread::spawn(move || {
        let mut reader = BufReader::new(stdout);
        let mut line = String::new();
        while let Ok(n) = reader.read_line(&mut line) {
            if n == 0 {
                break;
            }
            if line_tx.send(line.clone()).is_err() {
                break;
            }
            line.clear();
        }
    });

    if stdin
        .write_all(format!("{}\n", mcp::build_initialize_req(1)).as_bytes())
        .and_then(|_| stdin.flush())
        .is_err()
        || wait_rpc_line(&line_rx, 1, Duration::from_millis(5_000)).is_err()
    {
        cleanup_child(&mut child);
        return vec![ParityResult {
            runtime: spec.name.clone(),
            ok: false,
            rtt_ms: 0,
            detail: String::from("init failed"),
        }];
    }
    let _ = stdin.write_all(format!("{}\n", mcp::build_initialized_notif()).as_bytes());
    let _ = stdin.flush();

    let low = spec.name.to_ascii_lowercase();
    let cases: Vec<(&str, &str)> = if low == "ahk-mcp" {
        vec![
            (
                "ahk-mcp:v2.1",
                r#"{"source":"x := 1 + 1\n","interpreter":"v2.1"}"#,
            ),
            (
                "ahk-mcp:rust",
                r#"{"source":"x := 1 + 1\n","interpreter":"rust-v2.1"}"#,
            ),
        ]
    } else if low == "ahk-rust" {
        vec![("ahk-rust", r#"{"source":"x := 1 + 1\n","dialect":"v2.1"}"#)]
    } else {
        vec![(
            "ahk-headless",
            r#"{"source":"x := 1 + 1\n","dialect":"v2"}"#,
        )]
    };

    let mut out = Vec::new();
    for (i, (label, args_json)) in cases.into_iter().enumerate() {
        let id = 10 + i as i64;
        let t0 = Instant::now();
        let req = format!("{}\n", mcp::build_tool_call_req(id, "check", args_json));
        if stdin
            .write_all(req.as_bytes())
            .and_then(|_| stdin.flush())
            .is_err()
        {
            out.push(ParityResult {
                runtime: String::from(label),
                ok: false,
                rtt_ms: 0,
                detail: String::from("write failed"),
            });
            continue;
        }
        let r = match wait_rpc_line(&line_rx, id, Duration::from_millis(4_000)) {
            Ok(val) => match parse_smoke_check_reply(&val) {
                Ok(_) => (true, String::from("ok")),
                Err(e) => (false, e),
            },
            Err(e) => (false, e),
        };
        let ms = t0.elapsed().as_millis().min(u32::MAX as u128) as u32;
        out.push(ParityResult {
            runtime: String::from(label),
            ok: r.0,
            rtt_ms: ms,
            detail: r.1,
        });
    }

    drop(stdin);
    cleanup_child(&mut child);
    out
}

/// Watch config & binary files for mtime/size changes and wake UI when modified.
pub fn spawn_file_watcher(
    paths: Vec<PathBuf>,
    tx: Sender<()>,
    wake_handle: usize,
    wake_fn: fn(usize),
) {
    if paths.is_empty() {
        return;
    }
    thread::spawn(move || {
        let snap = |ps: &[PathBuf]| -> Vec<(u64, Option<SystemTime>)> {
            ps.iter()
                .map(|p| match fs::metadata(p) {
                    Ok(m) => (m.len(), m.modified().ok()),
                    Err(_) => (0, None),
                })
                .collect()
        };
        let mut prev = snap(&paths);
        loop {
            thread::sleep(Duration::from_secs(2));
            let next = snap(&paths);
            if next != prev {
                prev = next;
                if tx.send(()).is_err() {
                    break;
                }
                wake_fn(wake_handle);
            }
        }
    });
}

/// Spawn background worker threads to probe `specs` in parallel.
///
/// Each worker posts a `ProbeUpdate` on `tx` and calls `wake_fn(wake_handle)`.
pub fn spawn_probe_batch(
    specs: Vec<ServerSpec>,
    tx: Sender<ProbeUpdate>,
    wake_handle: usize,
    wake_fn: fn(usize),
) {
    for spec in specs {
        let tx_c = tx.clone();
        thread::spawn(move || {
            let upd = probe_one(&spec);
            let _ = tx_c.send(upd);
            wake_fn(wake_handle);
        });
    }
}

pub fn spawn_probe_batch_gen(
    generation: u64,
    specs: Vec<ServerSpec>,
    tx: Sender<(u64, ProbeUpdate)>,
    wake_handle: usize,
    wake_fn: fn(usize),
) {
    for spec in specs {
        let tx_c = tx.clone();
        thread::spawn(move || {
            let upd = probe_one(&spec);
            let _ = tx_c.send((generation, upd));
            wake_fn(wake_handle);
        });
    }
}

/// Probe a list of servers synchronously and return all updates.
pub fn probe_all_blocking(specs: &[ServerSpec]) -> Vec<ProbeUpdate> {
    let (tx, rx) = mpsc::channel();
    let count = specs.len();
    spawn_probe_batch(specs.to_vec(), tx, 0, |_| {});
    let mut out = Vec::with_capacity(count);
    for _ in 0..count {
        if let Ok(upd) = rx.recv() {
            out.push(upd);
        }
    }
    out
}

pub fn probe_one(spec: &ServerSpec) -> ProbeUpdate {
    if spec.disabled {
        return ProbeUpdate {
            server_name: spec.name.clone(),
            state: SemaphoreState::Disabled,
            rtt_ms: None,
            protocol_version: String::new(),
            server_name_info: String::new(),
            server_version_info: String::new(),
            tool_count: 0,
            tool_preview: Vec::new(),
            all_tools: Vec::new(),
            error: String::new(),
            telemetry: None,
        };
    }

    match &spec.transport {
        TransportSpec::Stdio {
            command,
            args,
            env,
            cwd,
        } => probe_stdio(spec, command, args, env, cwd.as_deref()),
        TransportSpec::Http { url, headers } => probe_http(spec, url, headers),
        TransportSpec::Tcp {
            host_port,
            has_token: _,
        } => probe_tcp(spec, host_port),
    }
}

fn err_update(name: &str, err: String) -> ProbeUpdate {
    ProbeUpdate {
        server_name: name.to_string(),
        state: SemaphoreState::Error,
        rtt_ms: None,
        protocol_version: String::new(),
        server_name_info: String::new(),
        server_version_info: String::new(),
        tool_count: 0,
        tool_preview: Vec::new(),
        all_tools: Vec::new(),
        error: err,
        telemetry: None,
    }
}

fn is_slow_launcher(command: &str) -> bool {
    let low = command.to_ascii_lowercase();
    low.ends_with("npx")
        || low.ends_with("npx.cmd")
        || low.ends_with("uvx")
        || low.ends_with("uvx.exe")
        || low.ends_with("node")
        || low.ends_with("node.exe")
        || low.ends_with("python")
        || low.ends_with("python.exe")
}

fn probe_stdio(
    spec: &ServerSpec,
    command: &str,
    args: &[String],
    env_vars: &[(String, String)],
    cwd: Option<&str>,
) -> ProbeUpdate {
    let mut cmd = build_stdio_command(command, args);
    cmd.stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());

    for (k, v) in env_vars {
        cmd.env(k, v);
    }
    if let Some(dir) = cwd
        && !dir.is_empty()
    {
        cmd.current_dir(dir);
    }

    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }

    let t0 = Instant::now();
    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => return err_update(&spec.name, format!("spawn failed: {e}")),
    };

    #[cfg(windows)]
    let _job = win_job::ScopedJob::attach(&child);

    let mut stdin = match child.stdin.take() {
        Some(s) => s,
        None => {
            cleanup_child(&mut child);
            return err_update(&spec.name, String::from("failed to open stdin"));
        }
    };
    let stdout = match child.stdout.take() {
        Some(s) => s,
        None => {
            cleanup_child(&mut child);
            return err_update(&spec.name, String::from("failed to open stdout"));
        }
    };
    let stderr_tail = std::sync::Arc::new(std::sync::Mutex::new(String::new()));
    if let Some(stderr) = child.stderr.take() {
        let tail_ref = stderr_tail.clone();
        thread::spawn(move || {
            let mut reader = BufReader::new(stderr);
            let mut buf = String::new();
            while let Ok(n) = reader.read_line(&mut buf) {
                if n == 0 {
                    break;
                }
                if let Ok(mut g) = tail_ref.lock() {
                    g.push_str(&buf);
                    if g.len() > 280 {
                        let mut cut = g.len() - 280;
                        while !g.is_char_boundary(cut) {
                            cut += 1;
                        }
                        g.drain(..cut);
                    }
                }
                buf.clear();
            }
        });
    }

    let (line_tx, line_rx) = mpsc::channel::<String>();
    thread::spawn(move || {
        let mut reader = BufReader::new(stdout);
        let mut line = String::new();
        while let Ok(n) = reader.read_line(&mut line) {
            if n == 0 {
                break;
            }
            if line_tx.send(line.clone()).is_err() {
                break;
            }
            line.clear();
        }
    });

    let timeout = if is_slow_launcher(command) {
        Duration::from_millis(12_000)
    } else {
        Duration::from_millis(6_000)
    };

    // 1. initialize
    let init_req = format!("{}\n", mcp::build_initialize_req(1));
    if let Err(e) = stdin
        .write_all(init_req.as_bytes())
        .and_then(|_| stdin.flush())
    {
        cleanup_child(&mut child);
        return err_update(&spec.name, format!("write failed: {e}"));
    }

    let init_res = match wait_rpc_line(&line_rx, 1, timeout) {
        Ok(v) => v,
        Err(e) => {
            let tail = stderr_tail
                .lock()
                .map(|g| g.trim().to_string())
                .unwrap_or_default();
            cleanup_child(&mut child);
            let msg = if tail.is_empty() {
                e
            } else {
                format!("{e} ({tail})")
            };
            return err_update(&spec.name, msg);
        }
    };
    let rtt_ms = t0.elapsed().as_millis().min(u32::MAX as u128) as u32;
    let init = extract_init_reply(&init_res);

    // 2. notifications/initialized
    let notif = format!("{}\n", mcp::build_initialized_notif());
    let _ = stdin
        .write_all(notif.as_bytes())
        .and_then(|_| stdin.flush());

    // 3. tools/list
    let mut tool_count = 0usize;
    let mut tool_preview = Vec::new();
    let mut all_tools = Vec::new();
    let list_req = format!("{}\n", mcp::build_tools_list_req(2));
    if stdin
        .write_all(list_req.as_bytes())
        .and_then(|_| stdin.flush())
        .is_ok()
        && let Ok(list_res) = wait_rpc_line(&line_rx, 2, Duration::from_millis(5_000))
    {
        let names = extract_tool_names(&list_res);
        tool_count = names.len();
        tool_preview = names.iter().take(8).cloned().collect();
        all_tools = names;
    }

    // 4. Deep introspection if this is ahk-mcp
    let mut telemetry: Option<AhkMcpTelemetry> = None;
    let is_ahk_mcp = spec.name.eq_ignore_ascii_case("ahk-mcp") || init.server_name == "ahk-mcp";
    if is_ahk_mcp {
        let ver_req = format!("{}\n", mcp::build_tool_call_req(3, "version", "{}"));
        if stdin
            .write_all(ver_req.as_bytes())
            .and_then(|_| stdin.flush())
            .is_ok()
            && let Ok(ver_res) = wait_rpc_line(&line_rx, 3, Duration::from_millis(5_000))
        {
            telemetry = parse_ahk_version_reply(&ver_res);
        }

        let compact = telemetry
            .as_ref()
            .map(|t| t.tool_profile == "compact")
            .unwrap_or(false);

        // Probe ghydra_status via tool_call (works in both compact & full profile)
        let gh_args = if compact {
            mcp::build_tool_call_req(4, "tool_call", r#"{"name":"ghydra_status","arguments":{}}"#)
        } else {
            mcp::build_tool_call_req(4, "ghydra_status", "{}")
        };
        let gh_req = format!("{gh_args}\n");
        if stdin
            .write_all(gh_req.as_bytes())
            .and_then(|_| stdin.flush())
            .is_ok()
            && let Ok(gh_res) = wait_rpc_line(&line_rx, 4, Duration::from_millis(3_000))
            && let Some((conn, url, prog)) = parse_ghydra_status_reply(&gh_res)
        {
            let tel = telemetry.get_or_insert_with(AhkMcpTelemetry::default);
            tel.ghydra_connected = conn;
            tel.ghydra_url = url;
            tel.ghydra_program = prog;
        }

        // Probe upstream_config (action: "list")
        let up_args = if compact {
            mcp::build_tool_call_req(
                5,
                "tool_call",
                r#"{"name":"upstream_config","arguments":{"action":"list"}}"#,
            )
        } else {
            mcp::build_tool_call_req(5, "upstream_config", r#"{"action":"list"}"#)
        };
        if stdin
            .write_all(format!("{up_args}\n").as_bytes())
            .and_then(|_| stdin.flush())
            .is_ok()
            && let Ok(up_res) = wait_rpc_line(&line_rx, 5, Duration::from_millis(2_500))
        {
            let ups = parse_upstream_list_reply(&up_res);
            if !ups.is_empty() {
                let tel = telemetry.get_or_insert_with(AhkMcpTelemetry::default);
                tel.upstreams = ups;
            }
        }

        // Probe debug_sessions
        let dbg_args = if compact {
            mcp::build_tool_call_req(
                6,
                "tool_call",
                r#"{"name":"debug_sessions","arguments":{}}"#,
            )
        } else {
            mcp::build_tool_call_req(6, "debug_sessions", "{}")
        };
        if stdin
            .write_all(format!("{dbg_args}\n").as_bytes())
            .and_then(|_| stdin.flush())
            .is_ok()
            && let Ok(dbg_res) = wait_rpc_line(&line_rx, 6, Duration::from_millis(2_500))
        {
            let cnt = parse_debug_sessions_reply(&dbg_res);
            let tel = telemetry.get_or_insert_with(AhkMcpTelemetry::default);
            tel.active_debug_sessions = cnt;
        }
    }

    drop(stdin);
    cleanup_child(&mut child);

    let mut state = SemaphoreState::Ok;
    if let Some(tel) = &telemetry
        && (tel.oracles.is_empty() || tel.oracles.iter().any(|o| !o.checksum_matched))
    {
        state = SemaphoreState::Degraded;
    }

    ProbeUpdate {
        server_name: spec.name.clone(),
        state,
        rtt_ms: Some(rtt_ms),
        protocol_version: init.protocol_version,
        server_name_info: init.server_name,
        server_version_info: init.server_version,
        tool_count,
        tool_preview,
        all_tools,
        error: String::new(),
        telemetry,
    }
}

fn wait_rpc_line(
    rx: &mpsc::Receiver<String>,
    want_id: i64,
    timeout: Duration,
) -> Result<ahk_mcp_monitor_core::json::JsonValue, String> {
    let deadline = Instant::now() + timeout;
    loop {
        let now = Instant::now();
        if now >= deadline {
            return Err(format!("timeout after {}ms", timeout.as_millis()));
        }
        let rem = deadline - now;
        match rx.recv_timeout(rem) {
            Ok(line) => {
                if let Some(res) = parse_rpc_response(&line, want_id) {
                    return res;
                }
            }
            Err(mpsc::RecvTimeoutError::Timeout) => {
                return Err(format!("timeout after {}ms", timeout.as_millis()));
            }
            Err(mpsc::RecvTimeoutError::Disconnected) => {
                return Err(String::from("EOF before reply"));
            }
        }
    }
}

fn build_stdio_command(command: &str, args: &[String]) -> Command {
    #[cfg(windows)]
    {
        let low = command.to_ascii_lowercase();
        let needs_cmd = low == "npx"
            || low == "npm"
            || low == "uvx"
            || low.ends_with(".cmd")
            || low.ends_with(".bat");
        if needs_cmd {
            let mut c = Command::new("cmd.exe");
            c.arg("/d").arg("/c").arg(command);
            c.args(args);
            return c;
        }
    }
    let mut c = Command::new(command);
    c.args(args);
    c
}

fn cleanup_child(child: &mut Child) {
    let _ = child.kill();
    let _ = child.wait();
}

fn connect_first_addr(addrs: &[SocketAddr], timeout: Duration) -> Result<TcpStream, String> {
    if addrs.is_empty() {
        return Err(String::from("no socket address"));
    }
    let mut last_err = String::from("connect failed");
    for addr in addrs {
        match TcpStream::connect_timeout(addr, timeout) {
            Ok(s) => return Ok(s),
            Err(e) => last_err = format!("{e}"),
        }
    }
    Err(last_err)
}

fn probe_tcp(spec: &ServerSpec, host_port: &str) -> ProbeUpdate {
    let t0 = Instant::now();
    let addrs: Vec<SocketAddr> = match host_port.to_socket_addrs() {
        Ok(it) => it.collect(),
        Err(e) => return err_update(&spec.name, format!("resolve failed: {e}")),
    };
    let mut stream = match connect_first_addr(&addrs, Duration::from_millis(4_000)) {
        Ok(s) => s,
        Err(e) => return err_update(&spec.name, format!("tcp connect failed: {e}")),
    };
    let _ = stream.set_read_timeout(Some(Duration::from_millis(5_000)));
    let _ = stream.set_write_timeout(Some(Duration::from_millis(5_000)));

    let init_req = format!("{}\n", mcp::build_initialize_req(1));
    if let Err(e) = stream
        .write_all(init_req.as_bytes())
        .and_then(|_| stream.flush())
    {
        return err_update(&spec.name, format!("tcp write failed: {e}"));
    }

    let cloned = match stream.try_clone() {
        Ok(s) => s,
        Err(e) => return err_update(&spec.name, format!("tcp clone failed: {e}")),
    };
    let mut reader = BufReader::new(cloned);
    let mut line = String::new();
    let mut init_res = None;
    for _ in 0..8 {
        line.clear();
        match reader.read_line(&mut line) {
            Ok(0) | Err(_) => break,
            Ok(_) => {
                if let Some(res) = parse_rpc_response(&line, 1) {
                    init_res = Some(res);
                    break;
                }
            }
        }
    }
    let Some(Ok(res_val)) = init_res else {
        return err_update(&spec.name, String::from("no valid MCP initialize reply"));
    };
    let rtt_ms = t0.elapsed().as_millis().min(u32::MAX as u128) as u32;
    let init = extract_init_reply(&res_val);

    let _ = stream.write_all(format!("{}\n", mcp::build_initialized_notif()).as_bytes());
    let _ = stream.write_all(format!("{}\n", mcp::build_tools_list_req(2)).as_bytes());
    let _ = stream.flush();

    let mut tool_count = 0usize;
    let mut tool_preview = Vec::new();
    let mut all_tools = Vec::new();
    for _ in 0..8 {
        line.clear();
        match reader.read_line(&mut line) {
            Ok(0) | Err(_) => break,
            Ok(_) => {
                if let Some(Ok(list_val)) = parse_rpc_response(&line, 2) {
                    let names = extract_tool_names(&list_val);
                    tool_count = names.len();
                    tool_preview = names.iter().take(8).cloned().collect();
                    all_tools = names;
                    break;
                }
            }
        }
    }

    ProbeUpdate {
        server_name: spec.name.clone(),
        state: SemaphoreState::Ok,
        rtt_ms: Some(rtt_ms),
        protocol_version: init.protocol_version,
        server_name_info: init.server_name,
        server_version_info: init.server_version,
        tool_count,
        tool_preview,
        all_tools,
        error: String::new(),
        telemetry: None,
    }
}

fn probe_http(spec: &ServerSpec, url: &str, headers: &[(String, String)]) -> ProbeUpdate {
    let t0 = Instant::now();
    let init_body = mcp::build_initialize_req(1);
    let (status, sess_id, body) = match http_post_json(url, headers, None, &init_body) {
        Ok(r) => r,
        Err(e) => return err_update(&spec.name, e),
    };
    if !(200..300).contains(&status) {
        return err_update(&spec.name, format!("HTTP {status}"));
    }
    let init_val = match parse_sse_json_payload(&body, 1) {
        Some(Ok(v)) => v,
        Some(Err(e)) => return err_update(&spec.name, e),
        None => return err_update(&spec.name, String::from("invalid HTTP MCP reply")),
    };
    let rtt_ms = t0.elapsed().as_millis().min(u32::MAX as u128) as u32;
    let init = extract_init_reply(&init_val);

    // Send notifications/initialized (best-effort)
    let _ = http_post_json(
        url,
        headers,
        sess_id.as_deref(),
        &mcp::build_initialized_notif(),
    );

    let mut tool_count = 0usize;
    let mut tool_preview = Vec::new();
    let mut all_tools = Vec::new();
    if let Ok((st2, _, list_body)) = http_post_json(
        url,
        headers,
        sess_id.as_deref(),
        &mcp::build_tools_list_req(2),
    ) && (200..300).contains(&st2)
        && let Some(Ok(list_val)) = parse_sse_json_payload(&list_body, 2)
    {
        let names = extract_tool_names(&list_val);
        tool_count = names.len();
        tool_preview = names.iter().take(8).cloned().collect();
        all_tools = names;
    }

    ProbeUpdate {
        server_name: spec.name.clone(),
        state: SemaphoreState::Ok,
        rtt_ms: Some(rtt_ms),
        protocol_version: init.protocol_version,
        server_name_info: init.server_name,
        server_version_info: init.server_version,
        tool_count,
        tool_preview,
        all_tools,
        error: String::new(),
        telemetry: None,
    }
}

fn parse_url_parts(url: &str) -> Result<(bool, String, u16, String), String> {
    let (secure, rest) = if let Some(r) = url.strip_prefix("https://") {
        (true, r)
    } else if let Some(r) = url.strip_prefix("http://") {
        (false, r)
    } else {
        return Err(String::from("unsupported URL scheme"));
    };
    let (authority, path_string) = match rest.find(['/', '?']) {
        Some(idx) if rest.as_bytes()[idx] == b'?' => (&rest[..idx], format!("/{}", &rest[idx..])),
        Some(idx) => (&rest[..idx], rest[idx..].to_string()),
        None => (rest, String::from("/")),
    };
    let path = path_string.as_str();
    let (host, port) = if let Some(col) = authority.rfind(':') {
        let p_str = &authority[col + 1..];
        if let Ok(p) = p_str.parse::<u16>() {
            (&authority[..col], p)
        } else {
            (authority, if secure { 443 } else { 80 })
        }
    } else {
        (authority, if secure { 443 } else { 80 })
    };
    if host.is_empty() {
        return Err(String::from("empty URL host"));
    }
    Ok((secure, host.to_string(), port, path.to_string()))
}

#[cfg(windows)]
fn http_post_json(
    url: &str,
    headers: &[(String, String)],
    session_id: Option<&str>,
    body: &str,
) -> Result<(u16, Option<String>, String), String> {
    win_http::post(url, headers, session_id, body)
}

#[cfg(not(windows))]
fn decode_chunked_body(raw: &str) -> String {
    let mut out = String::new();
    let mut rest = raw;
    while !rest.is_empty() {
        let line_end = rest.find('\n').unwrap_or(rest.len());
        let hex = rest[..line_end]
            .trim()
            .split(';')
            .next()
            .unwrap_or("")
            .trim();
        let Ok(len) = usize::from_str_radix(hex, 16) else {
            return raw.to_string();
        };
        if line_end >= rest.len() {
            break;
        }
        rest = &rest[line_end + 1..];
        if len == 0 {
            break;
        }
        if len > rest.len() {
            out.push_str(rest);
            break;
        }
        out.push_str(&rest[..len]);
        rest = &rest[len..];
        if let Some(after) = rest.strip_prefix("\r\n") {
            rest = after;
        } else if let Some(after) = rest.strip_prefix('\n') {
            rest = after;
        }
    }
    out
}

#[cfg(not(windows))]
fn split_http_head_body(raw: &str) -> (&str, &str) {
    let mut cur = raw;
    loop {
        let Some((head, body)) = cur
            .split_once("\r\n\r\n")
            .or_else(|| cur.split_once("\n\n"))
        else {
            return (cur, "");
        };
        let trimmed = body.trim_start();
        if trimmed.starts_with("HTTP/") {
            cur = trimmed;
            continue;
        }
        return (head, body);
    }
}

#[cfg(not(windows))]
fn parse_raw_http_response(raw: &str) -> (u16, Option<String>, String) {
    let (head, raw_body) = split_http_head_body(raw);
    let mut lines = head.lines();
    let status = lines
        .next()
        .and_then(|l| l.split_whitespace().nth(1))
        .and_then(|s| s.parse::<u16>().ok())
        .unwrap_or(0);
    let mut new_sid = None;
    let mut chunked = false;
    for hl in lines {
        if let Some((k, v)) = hl.split_once(':') {
            let kl = k.trim();
            if kl.eq_ignore_ascii_case("mcp-session-id") {
                new_sid = Some(v.trim().to_string());
            } else if kl.eq_ignore_ascii_case("transfer-encoding")
                && v.to_ascii_lowercase().contains("chunked")
            {
                chunked = true;
            }
        }
    }
    let body = if chunked {
        decode_chunked_body(raw_body)
    } else {
        raw_body.to_string()
    };
    (status, new_sid, body)
}

#[cfg(not(windows))]
fn http_post_via_curl(
    url: &str,
    headers: &[(String, String)],
    session_id: Option<&str>,
    body: &str,
) -> Result<(u16, Option<String>, String), String> {
    let mut cmd = Command::new("curl");
    cmd.args(["-sS", "--max-time", "8", "-i", "-X", "POST"])
        .args(["-H", "Content-Type: application/json"])
        .args(["-H", "Accept: application/json, text/event-stream"]);
    if let Some(sid) = session_id {
        cmd.arg("-H").arg(format!("Mcp-Session-Id: {sid}"));
    }
    for (k, v) in headers {
        cmd.arg("-H").arg(format!("{k}: {v}"));
    }
    cmd.args(["--data-binary", "@-", url])
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());

    let mut child = cmd
        .spawn()
        .map_err(|e| format!("https requires curl on unix: {e}"))?;
    if let Some(mut stdin) = child.stdin.take() {
        let _ = stdin.write_all(body.as_bytes());
    }
    let out = child
        .wait_with_output()
        .map_err(|e| format!("curl wait failed: {e}"))?;
    if !out.status.success() {
        let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
        return Err(if err.is_empty() {
            format!("curl exit {}", out.status)
        } else {
            err
        });
    }
    let raw = String::from_utf8_lossy(&out.stdout);
    Ok(parse_raw_http_response(&raw))
}

#[cfg(not(windows))]
fn http_post_json(
    url: &str,
    headers: &[(String, String)],
    session_id: Option<&str>,
    body: &str,
) -> Result<(u16, Option<String>, String), String> {
    let (secure, host, port, path) = parse_url_parts(url)?;
    if secure {
        return http_post_via_curl(url, headers, session_id, body);
    }
    let addr_str = format!("{host}:{port}");
    let addrs: Vec<SocketAddr> = addr_str
        .to_socket_addrs()
        .map_err(|e| format!("resolve failed: {e}"))?
        .collect();
    let mut stream = connect_first_addr(&addrs, Duration::from_millis(4_000))
        .map_err(|e| format!("http connect failed: {e}"))?;
    let _ = stream.set_read_timeout(Some(Duration::from_millis(5_000)));

    let mut req = format!(
        "POST {path} HTTP/1.1\r\nHost: {host}:{port}\r\nContent-Type: application/json\r\nAccept: application/json, text/event-stream\r\nConnection: close\r\nContent-Length: {}\r\n",
        body.len()
    );
    if let Some(sid) = session_id {
        req.push_str(&format!("Mcp-Session-Id: {sid}\r\n"));
    }
    for (k, v) in headers {
        req.push_str(&format!("{k}: {v}\r\n"));
    }
    req.push_str("\r\n");
    req.push_str(body);

    stream
        .write_all(req.as_bytes())
        .map_err(|e| format!("http write failed: {e}"))?;

    const MAX_HTTP_BYTES: usize = 2 * 1024 * 1024;
    let mut raw_bytes = Vec::new();
    let mut chunk = [0u8; 8192];
    loop {
        match stream.read(&mut chunk) {
            Ok(0) => break,
            Ok(n) => {
                if raw_bytes.len() + n > MAX_HTTP_BYTES {
                    return Err(String::from("HTTP response exceeded 2 MiB limit"));
                }
                raw_bytes.extend_from_slice(&chunk[..n]);
            }
            Err(_) => break,
        }
    }
    let raw = String::from_utf8_lossy(&raw_bytes);
    Ok(parse_raw_http_response(&raw))
}

#[cfg(windows)]
#[allow(clippy::upper_case_acronyms)]
mod win_job {
    use core::ffi::c_void;
    use std::os::windows::io::AsRawHandle;
    use std::process::Child;

    type HANDLE = *mut c_void;
    type BOOL = i32;
    type DWORD = u32;

    const JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE: DWORD = 0x2000;
    const JOB_OBJECT_EXTENDED_LIMIT_INFORMATION: i32 = 9;

    #[repr(C)]
    #[derive(Default)]
    struct JobObjectBasicLimitInformation {
        per_process_user_time_limit: i64,
        per_job_user_time_limit: i64,
        limit_flags: DWORD,
        minimum_working_set_size: usize,
        maximum_working_set_size: usize,
        active_process_limit: DWORD,
        affinity: usize,
        priority_class: DWORD,
        scheduling_class: DWORD,
    }

    #[repr(C)]
    #[derive(Default)]
    struct IoCounters {
        read_operation_count: u64,
        write_operation_count: u64,
        other_operation_count: u64,
        read_transfer_count: u64,
        write_transfer_count: u64,
        other_transfer_count: u64,
    }

    #[repr(C)]
    #[derive(Default)]
    struct JobObjectExtendedLimitInformation {
        basic_limit_information: JobObjectBasicLimitInformation,
        io_info: IoCounters,
        process_memory_limit: usize,
        job_memory_limit: usize,
        peak_process_memory_used: usize,
        peak_job_memory_used: usize,
    }

    #[link(name = "kernel32")]
    unsafe extern "system" {
        fn CreateJobObjectW(lpJobAttributes: *mut c_void, lpName: *const u16) -> HANDLE;
        fn SetInformationJobObject(
            hJob: HANDLE,
            JobObjectInformationClass: i32,
            lpJobObjectInformation: *const c_void,
            cbJobObjectInformationLength: DWORD,
        ) -> BOOL;
        fn AssignProcessToJobObject(hJob: HANDLE, hProcess: HANDLE) -> BOOL;
        fn TerminateJobObject(hJob: HANDLE, uExitCode: u32) -> BOOL;
        fn CloseHandle(hObject: HANDLE) -> BOOL;
    }

    pub struct ScopedJob(HANDLE);

    impl ScopedJob {
        pub fn attach(child: &Child) -> Option<Self> {
            unsafe {
                let job = CreateJobObjectW(core::ptr::null_mut(), core::ptr::null());
                if job.is_null() {
                    return None;
                }
                let mut info = JobObjectExtendedLimitInformation::default();
                info.basic_limit_information.limit_flags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                SetInformationJobObject(
                    job,
                    JOB_OBJECT_EXTENDED_LIMIT_INFORMATION,
                    (&info as *const JobObjectExtendedLimitInformation).cast::<c_void>(),
                    core::mem::size_of::<JobObjectExtendedLimitInformation>() as DWORD,
                );
                let proc_h = child.as_raw_handle() as HANDLE;
                AssignProcessToJobObject(job, proc_h);
                Some(Self(job))
            }
        }
    }

    impl Drop for ScopedJob {
        fn drop(&mut self) {
            unsafe {
                if !self.0.is_null() {
                    TerminateJobObject(self.0, 1);
                    CloseHandle(self.0);
                }
            }
        }
    }
}

#[cfg(windows)]
#[allow(clippy::upper_case_acronyms)]
mod win_http {
    use core::ffi::c_void;

    use super::parse_url_parts;

    type HINTERNET = *mut c_void;
    type BOOL = i32;
    type DWORD = u32;

    const WINHTTP_ACCESS_TYPE_DEFAULT_PROXY: DWORD = 0;
    const WINHTTP_FLAG_SECURE: DWORD = 0x0080_0000;
    const WINHTTP_ADDREQ_FLAG_ADD: DWORD = 0x2000_0000;
    const WINHTTP_QUERY_STATUS_CODE: DWORD = 19;
    const WINHTTP_QUERY_FLAG_NUMBER: DWORD = 0x2000_0000;
    const WINHTTP_QUERY_CUSTOM: DWORD = 65535;

    #[link(name = "winhttp")]
    unsafe extern "system" {
        fn WinHttpOpen(
            pszAgentW: *const u16,
            dwAccessType: DWORD,
            pszProxyW: *const u16,
            pszProxyBypassW: *const u16,
            dwFlags: DWORD,
        ) -> HINTERNET;
        fn WinHttpSetTimeouts(
            hInternet: HINTERNET,
            nResolveTimeout: i32,
            nConnectTimeout: i32,
            nSendTimeout: i32,
            nReceiveTimeout: i32,
        ) -> BOOL;
        fn WinHttpConnect(
            hSession: HINTERNET,
            pswzServerName: *const u16,
            nServerPort: u16,
            dwReserved: DWORD,
        ) -> HINTERNET;
        fn WinHttpOpenRequest(
            hConnect: HINTERNET,
            pwszVerb: *const u16,
            pwszObjectName: *const u16,
            pwszVersion: *const u16,
            pwszReferrer: *const u16,
            ppwszAcceptTypes: *const *const u16,
            dwFlags: DWORD,
        ) -> HINTERNET;
        fn WinHttpAddRequestHeaders(
            hRequest: HINTERNET,
            lpszHeaders: *const u16,
            dwHeadersLength: DWORD,
            dwModifiers: DWORD,
        ) -> BOOL;
        fn WinHttpSendRequest(
            hRequest: HINTERNET,
            lpszHeaders: *const u16,
            dwHeadersLength: DWORD,
            lpOptional: *const c_void,
            dwOptionalLength: DWORD,
            dwTotalLength: DWORD,
            dwContext: usize,
        ) -> BOOL;
        fn WinHttpReceiveResponse(hRequest: HINTERNET, lpReserved: *mut c_void) -> BOOL;
        fn WinHttpQueryHeaders(
            hRequest: HINTERNET,
            dwInfoLevel: DWORD,
            pwszName: *const u16,
            lpBuffer: *mut c_void,
            lpdwBufferLength: *mut DWORD,
            lpdwIndex: *mut DWORD,
        ) -> BOOL;
        fn WinHttpReadData(
            hRequest: HINTERNET,
            lpBuffer: *mut c_void,
            dwNumberOfBytesToRead: DWORD,
            lpdwNumberOfBytesRead: *mut DWORD,
        ) -> BOOL;
        fn WinHttpCloseHandle(hInternet: HINTERNET) -> BOOL;
    }

    fn wide(s: &str) -> Vec<u16> {
        let mut v: Vec<u16> = s.encode_utf16().collect();
        v.push(0);
        v
    }

    pub fn post(
        url: &str,
        headers: &[(String, String)],
        session_id: Option<&str>,
        body: &str,
    ) -> Result<(u16, Option<String>, String), String> {
        let (secure, host, port, path) = parse_url_parts(url)?;
        unsafe {
            let agent = wide("ahk-mcp-monitor/0.1");
            let session = WinHttpOpen(
                agent.as_ptr(),
                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                core::ptr::null(),
                core::ptr::null(),
                0,
            );
            if session.is_null() {
                return Err(String::from("WinHttpOpen failed"));
            }
            WinHttpSetTimeouts(session, 4000, 4000, 5000, 5000);

            let host_w = wide(&host);
            let conn = WinHttpConnect(session, host_w.as_ptr(), port, 0);
            if conn.is_null() {
                WinHttpCloseHandle(session);
                return Err(String::from("WinHttpConnect failed"));
            }

            let verb = wide("POST");
            let path_w = wide(&path);
            let flags = if secure { WINHTTP_FLAG_SECURE } else { 0 };
            let req = WinHttpOpenRequest(
                conn,
                verb.as_ptr(),
                path_w.as_ptr(),
                core::ptr::null(),
                core::ptr::null(),
                core::ptr::null(),
                flags,
            );
            if req.is_null() {
                WinHttpCloseHandle(conn);
                WinHttpCloseHandle(session);
                return Err(String::from("WinHttpOpenRequest failed"));
            }

            let mut hdrs = String::from(
                "Content-Type: application/json\r\nAccept: application/json, text/event-stream\r\n",
            );
            if let Some(sid) = session_id {
                hdrs.push_str(&format!("Mcp-Session-Id: {sid}\r\n"));
            }
            for (k, v) in headers {
                hdrs.push_str(&format!("{k}: {v}\r\n"));
            }
            let hdrs_w = wide(&hdrs);
            WinHttpAddRequestHeaders(
                req,
                hdrs_w.as_ptr(),
                (hdrs_w.len() - 1) as DWORD,
                WINHTTP_ADDREQ_FLAG_ADD,
            );

            let sent = WinHttpSendRequest(
                req,
                core::ptr::null(),
                0,
                body.as_ptr().cast::<c_void>(),
                body.len() as DWORD,
                body.len() as DWORD,
                0,
            );
            if sent == 0 || WinHttpReceiveResponse(req, core::ptr::null_mut()) == 0 {
                WinHttpCloseHandle(req);
                WinHttpCloseHandle(conn);
                WinHttpCloseHandle(session);
                return Err(String::from("HTTP request failed / unreachable"));
            }

            let mut status: DWORD = 0;
            let mut st_len: DWORD = core::mem::size_of::<DWORD>() as DWORD;
            WinHttpQueryHeaders(
                req,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                core::ptr::null(),
                (&mut status as *mut DWORD).cast::<c_void>(),
                &mut st_len,
                core::ptr::null_mut(),
            );

            let sid_name = wide("Mcp-Session-Id");
            let mut sid_buf = [0u16; 256];
            let mut sid_len: DWORD = (sid_buf.len() * 2) as DWORD;
            let new_sid = if WinHttpQueryHeaders(
                req,
                WINHTTP_QUERY_CUSTOM,
                sid_name.as_ptr(),
                sid_buf.as_mut_ptr().cast::<c_void>(),
                &mut sid_len,
                core::ptr::null_mut(),
            ) != 0
            {
                let chars = (sid_len as usize) / 2;
                let s = String::from_utf16_lossy(&sid_buf[..chars]);
                let t = s.trim_matches('\0').trim().to_string();
                if t.is_empty() { None } else { Some(t) }
            } else {
                None
            };

            let mut resp_bytes = Vec::new();
            let mut chunk = [0u8; 4096];
            loop {
                let mut read: DWORD = 0;
                if WinHttpReadData(
                    req,
                    chunk.as_mut_ptr().cast::<c_void>(),
                    chunk.len() as DWORD,
                    &mut read,
                ) == 0
                    || read == 0
                {
                    break;
                }
                resp_bytes.extend_from_slice(&chunk[..read as usize]);
                if resp_bytes.len() > 2 * 1024 * 1024 {
                    break;
                }
            }

            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            WinHttpCloseHandle(session);

            Ok((
                status as u16,
                new_sid,
                String::from_utf8_lossy(&resp_bytes).into_owned(),
            ))
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_url_parts_and_ports() {
        assert_eq!(
            parse_url_parts("https://api.example.com/mcp").unwrap(),
            (
                true,
                String::from("api.example.com"),
                443,
                String::from("/mcp")
            )
        );
        assert_eq!(
            parse_url_parts("http://127.0.0.1:8192/rpc").unwrap(),
            (false, String::from("127.0.0.1"), 8192, String::from("/rpc"))
        );
        assert!(parse_url_parts("ftp://example.com").is_err());
    }

    #[cfg(not(windows))]
    #[test]
    fn decodes_http_chunked_transfer_encoding() {
        let raw = "HTTP/1.1 200 OK\r\nMcp-Session-Id: sid-9\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
        let (st, sid, body) = parse_raw_http_response(raw);
        assert_eq!(st, 200);
        assert_eq!(sid.as_deref(), Some("sid-9"));
        assert_eq!(body, "hello world");
    }
}
