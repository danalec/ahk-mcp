// SPDX-License-Identifier: Apache-2.0

//! Config discovery for `mcp_config.json`, `oracles.json`, and local `ahk-mcp.exe`.

use std::env;
use std::fs;
use std::path::{Path, PathBuf};

use ahk_mcp_monitor_core::config::{
    LoadedConfig, ServerSpec, TransportSpec, parse_mcp_config_json, parse_oracles_json,
};

pub fn load_workspace_config(
    explicit_mcp: Option<&Path>,
    explicit_oracles: Option<&Path>,
) -> LoadedConfig {
    let mut cfg = LoadedConfig::default();

    // 1. Discover mcp_config.json
    let mcp_path = explicit_mcp
        .map(PathBuf::from)
        .or_else(find_default_mcp_config);

    if let Some(p) = mcp_path {
        if let Ok(text) = fs::read_to_string(&p) {
            let label = p
                .file_name()
                .and_then(|n| n.to_str())
                .unwrap_or("mcp_config.json");
            cfg.servers = parse_mcp_config_json(&text, label);
            cfg.config_label = p.to_string_lossy().into_owned();
        }
    }

    // 2. Discover oracles.json
    let oracles_path = explicit_oracles
        .map(PathBuf::from)
        .or_else(find_default_oracles_json);

    if let Some(p) = oracles_path {
        if let Ok(text) = fs::read_to_string(&p) {
            parse_oracles_json(&text, &mut cfg);
        }
    }

    // 3. Fallback: if ahk-mcp is not in mcp_config.json, look next to self or cwd/bin
    let has_ahk_mcp = cfg
        .servers
        .iter()
        .any(|s| s.name.eq_ignore_ascii_case("ahk-mcp"));
    if !has_ahk_mcp {
        if let Some(exe) = find_local_ahk_mcp() {
            let mut args = Vec::new();
            if let Some(op) = find_default_oracles_json() {
                args.push(String::from("--config"));
                args.push(op.to_string_lossy().into_owned());
            }
            if let Some(prof) = exe.parent().and_then(|d| d.parent()).map(|r| r.join("profiles")) {
                if prof.is_dir() {
                    args.push(String::from("--profiles-dir"));
                    args.push(prof.to_string_lossy().into_owned());
                }
            }
            cfg.servers.insert(
                0,
                ServerSpec {
                    name: String::from("ahk-mcp"),
                    transport: TransportSpec::Stdio {
                        command: exe.to_string_lossy().into_owned(),
                        args,
                        env: Vec::new(),
                        cwd: None,
                    },
                    disabled: false,
                    is_ahk_ecosystem: true,
                    source: String::from("local-bin"),
                    reference_mcp: None,
                    rust_ahk_arg: None,
                },
            );
            if cfg.config_label.is_empty() {
                cfg.config_label = String::from("local ahk-mcp.exe");
            }
        }
    }

    // 4. Merge any upstreams from oracles.json that aren't already listed
    for up in cfg.upstreams.clone() {
        if !cfg.servers.iter().any(|s| s.name == up.name) {
            cfg.servers.push(up);
        }
    }

    cfg
}

pub fn find_default_mcp_config() -> Option<PathBuf> {
    let mut candidates = Vec::new();
    if let Ok(home) = env::var("USERPROFILE").or_else(|_| env::var("HOME")) {
        let h = PathBuf::from(home);
        candidates.push(h.join(".gemini").join("antigravity").join("mcp_config.json"));
        candidates.push(h.join(".gemini").join("config").join("mcp_config.json"));
    }
    if let Ok(appdata) = env::var("APPDATA") {
        candidates.push(
            PathBuf::from(appdata)
                .join("Claude")
                .join("claude_desktop_config.json"),
        );
    }
    candidates.into_iter().find(|p| p.is_file())
}

pub fn find_default_oracles_json() -> Option<PathBuf> {
    let mut candidates = Vec::new();
    if let Ok(exe) = env::current_exe() {
        if let Some(dir) = exe.parent() {
            candidates.push(dir.join("oracles.json"));
            if let Some(parent) = dir.parent() {
                candidates.push(parent.join("oracles.json"));
            }
        }
    }
    if let Ok(cwd) = env::current_dir() {
        candidates.push(cwd.join("oracles.json"));
        if let Some(parent) = cwd.parent() {
            candidates.push(parent.join("oracles.json"));
        }
    }
    candidates.into_iter().find(|p| p.is_file())
}

fn find_local_ahk_mcp() -> Option<PathBuf> {
    let mut candidates = Vec::new();
    if let Ok(exe) = env::current_exe() {
        if let Some(dir) = exe.parent() {
            candidates.push(dir.join("ahk-mcp.exe"));
        }
    }
    if let Ok(cwd) = env::current_dir() {
        candidates.push(cwd.join("bin").join("ahk-mcp.exe"));
        candidates.push(cwd.join("ahk-mcp.exe"));
    }
    candidates.into_iter().find(|p| p.is_file())
}
