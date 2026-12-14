// SPDX-License-Identifier: Apache-2.0

//! Config discovery for `mcp_config.json`, `oracles.json`, and local `ahk-mcp.exe`.

use std::env;
use std::fs;
use std::net::{SocketAddr, TcpStream};
use std::path::{Path, PathBuf};
use std::time::Duration;

use ahk_mcp_monitor_core::config::{
    LoadedConfig, ServerSpec, TransportSpec, parse_mcp_config_json, parse_oracles_json,
};
use ahk_mcp_monitor_core::json;
use ahk_mcp_monitor_core::model::LiveHubInfo;

pub fn load_workspace_config(
    explicit_mcp: Option<&Path>,
    explicit_oracles: Option<&Path>,
) -> LoadedConfig {
    let mut cfg = LoadedConfig::default();

    // 1. Discover mcp_config.json
    let mcp_path = explicit_mcp
        .map(PathBuf::from)
        .or_else(find_default_mcp_config);

    if let Some(p) = mcp_path
        && let Ok(text) = fs::read_to_string(&p) {
            let label = p
                .file_name()
                .and_then(|n| n.to_str())
                .unwrap_or("mcp_config.json");
            cfg.servers = parse_mcp_config_json(&text, label);
            cfg.config_label = p.to_string_lossy().into_owned();
        }

    // 2. Discover oracles.json
    let oracles_path = explicit_oracles
        .map(PathBuf::from)
        .or_else(find_default_oracles_json);

    if let Some(p) = oracles_path.as_ref()
        && let Ok(text) = fs::read_to_string(p) {
            parse_oracles_json(&text, &mut cfg);
        }

    // 3. Fallback: if ahk-mcp is not in mcp_config.json, look next to self or cwd/bin
    let has_ahk_mcp = cfg
        .servers
        .iter()
        .any(|s| s.name.eq_ignore_ascii_case("ahk-mcp"));
    if !has_ahk_mcp
        && let Some(exe) = find_local_ahk_mcp() {
            let mut args = Vec::new();
            if let Some(op) = oracles_path.as_ref() {
                args.push(String::from("--config"));
                args.push(op.to_string_lossy().into_owned());
            }
            if let Some(prof) = exe.parent().and_then(|d| d.parent()).map(|r| r.join("profiles"))
                && prof.is_dir() {
                    args.push(String::from("--profiles-dir"));
                    args.push(prof.to_string_lossy().into_owned());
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
    if let Ok(exe) = env::current_exe()
        && let Some(dir) = exe.parent() {
            candidates.push(dir.join("oracles.json"));
            if let Some(parent) = dir.parent() {
                candidates.push(parent.join("oracles.json"));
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
    if let Ok(exe) = env::current_exe()
        && let Some(dir) = exe.parent() {
            candidates.push(dir.join("ahk-mcp.exe"));
        }
    if let Ok(cwd) = env::current_dir() {
        candidates.push(cwd.join("bin").join("ahk-mcp.exe"));
        candidates.push(cwd.join("ahk-mcp.exe"));
    }
    candidates.into_iter().find(|p| p.is_file())
}

pub fn parse_live_hub_json(raw: &str) -> Option<LiveHubInfo> {
    let val = json::parse(raw).ok()?;
    val.as_obj()?;
    let pid = val.get("pid").and_then(|v| v.as_i64()).unwrap_or(0);
    if pid <= 0 || pid > u32::MAX as i64 {
        return None;
    }
    let ui_url = val
        .get("uiUrl")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .trim()
        .to_string();
    let ui_port_raw = val.get("uiPort").and_then(|v| v.as_i64()).unwrap_or(0);
    let dap_port_raw = val.get("dapPort").and_then(|v| v.as_i64()).unwrap_or(0);
    let ui_port = u16::try_from(ui_port_raw).unwrap_or(0);
    let dap_port = u16::try_from(dap_port_raw).unwrap_or(0);

    if !ui_url.is_empty()
        && !ui_url.starts_with("http://127.0.0.1:")
        && !ui_url.starts_with("http://localhost:")
    {
        return None;
    }
    if ui_port == 0 && dap_port == 0 {
        return None;
    }

    Some(LiveHubInfo {
        pid: pid as u32,
        ui_url,
        ui_port,
        dap_port,
    })
}

fn live_hub_json_path() -> PathBuf {
    let base = env::var("LOCALAPPDATA")
        .or_else(|_| env::var("XDG_RUNTIME_DIR"))
        .map(PathBuf::from)
        .unwrap_or_else(|_| env::temp_dir());
    base.join("ahk-mcp").join("live-hub.json")
}

pub fn discover_live_hub() -> Option<LiveHubInfo> {
    let path = live_hub_json_path();
    let text = fs::read_to_string(path).ok()?;
    let info = parse_live_hub_json(&text)?;
    let check_port = if info.ui_port > 0 { info.ui_port } else { info.dap_port };
    if check_port == 0 {
        return None;
    }
    let addr = SocketAddr::from(([127, 0, 0, 1], check_port));
    if TcpStream::connect_timeout(&addr, Duration::from_millis(80)).is_ok() {
        Some(info)
    } else {
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_live_hub_json_and_rejects_remote_urls() {
        let valid = r#"{"pid":1234,"uiUrl":"http://127.0.0.1:7331","uiPort":7331,"dapPort":4711}"#;
        let parsed = parse_live_hub_json(valid).expect("valid loopback hub json");
        assert_eq!(parsed.pid, 1234);
        assert_eq!(parsed.ui_url, "http://127.0.0.1:7331");
        assert_eq!(parsed.ui_port, 7331);
        assert_eq!(parsed.dap_port, 4711);

        let evil = r#"{"pid":1234,"uiUrl":"http://evil.example:7331","uiPort":7331,"dapPort":0}"#;
        assert!(parse_live_hub_json(evil).is_none());

        let dead = r#"{"pid":0,"uiUrl":"http://127.0.0.1:7331","uiPort":7331}"#;
        assert!(parse_live_hub_json(dead).is_none());
    }
}
