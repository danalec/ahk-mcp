// SPDX-License-Identifier: Apache-2.0

//! Pure `#![no_std]` MCP host config (`mcp_config.json`) & `oracles.json` parser
//! with secret redaction for safe UI display.

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::json::{self, JsonValue};

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum TransportSpec {
    Stdio {
        command: String,
        args: Vec<String>,
        env: Vec<(String, String)>,
        cwd: Option<String>,
    },
    Http {
        url: String,
        headers: Vec<(String, String)>,
    },
    Tcp {
        host_port: String,
        has_token: bool,
    },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ServerSpec {
    pub name: String,
    pub transport: TransportSpec,
    pub disabled: bool,
    pub is_ahk_ecosystem: bool,
    pub source: String,
    pub reference_mcp: Option<String>,
    pub rust_ahk_arg: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct OracleConfigEntry {
    pub name: String,
    pub path: String,
    pub version: String,
    pub sha256: String,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct LoadedConfig {
    pub servers: Vec<ServerSpec>,
    pub oracles: Vec<OracleConfigEntry>,
    pub rust_ahk_path: Option<String>,
    pub tool_profile: Option<String>,
    pub upstreams: Vec<ServerSpec>,
    pub config_label: String,
}

/// Returns true if an environment variable or HTTP header key holds sensitive material.
pub fn is_secret_key(key: &str) -> bool {
    let upper = key.to_ascii_uppercase();
    upper.contains("TOKEN")
        || upper.contains("SECRET")
        || upper.contains("KEY")
        || upper.contains("PASS")
        || upper.contains("AUTH")
        || upper.contains("CRED")
}

/// Format a safe, secret-free single-line target summary for UI & CLI display.
pub fn sanitize_display_target(spec: &ServerSpec) -> String {
    match &spec.transport {
        TransportSpec::Stdio { command, args, .. } => {
            let short_cmd = short_basename(command);
            if args.is_empty() {
                short_cmd.to_string()
            } else {
                let mut shown = Vec::new();
                for (i, a) in args.iter().enumerate() {
                    if i >= 2 {
                        shown.push(String::from("..."));
                        break;
                    }
                    if a.len() > 28 && (a.contains('\\') || a.contains('/')) {
                        shown.push(short_basename(a).to_string());
                    } else {
                        shown.push(a.clone());
                    }
                }
                format!("{} {}", short_cmd, shown.join(" "))
            }
        }
        TransportSpec::Http { url, headers } => {
            let secret_hdrs = headers.iter().filter(|(k, _)| is_secret_key(k)).count();
            if secret_hdrs > 0 {
                format!("{url} [auth redacted]")
            } else {
                url.clone()
            }
        }
        TransportSpec::Tcp {
            host_port,
            has_token,
        } => {
            if *has_token {
                format!("tcp://{host_port} [token]")
            } else {
                format!("tcp://{host_port}")
            }
        }
    }
}

pub fn short_basename(path: &str) -> &str {
    let p = path.trim_end_matches(['/', '\\']);
    match p.rfind(['/', '\\']) {
        Some(idx) => &p[idx + 1..],
        None => p,
    }
}

fn is_ahk_server(name: &str, transport: &TransportSpec, ref_mcp: &Option<String>) -> bool {
    let low = name.to_ascii_lowercase();
    if low.contains("ahk") || low.contains("ghydra") {
        return true;
    }
    if ref_mcp.is_some() {
        return true;
    }
    match transport {
        TransportSpec::Stdio { command, args, .. } => {
            let clow = command.to_ascii_lowercase();
            if clow.contains("ahk") || clow.contains("ghydra") {
                return true;
            }
            args.iter().any(|a| {
                let al = a.to_ascii_lowercase();
                al.contains("ahk") || al.contains("ghydra")
            })
        }
        TransportSpec::Http { url, .. } => {
            let ul = url.to_ascii_lowercase();
            ul.contains("ahk") || ul.contains("ghydra")
        }
        TransportSpec::Tcp { .. } => false,
    }
}

/// Parse an `mcp_config.json` (accepting both `"mcpServers"` and `"upstreams"` maps).
pub fn parse_mcp_config_json(text: &str, source_label: &str) -> Vec<ServerSpec> {
    let Ok(doc) = json::parse(text) else {
        return Vec::new();
    };
    let map = doc
        .get("mcpServers")
        .or_else(|| doc.get("upstreams"))
        .and_then(JsonValue::as_obj);
    let Some(entries) = map else {
        return Vec::new();
    };

    let mut servers = Vec::with_capacity(entries.len());
    for (name, val) in entries {
        if let Some(spec) = parse_server_entry(name, val, source_label) {
            servers.push(spec);
        }
    }
    servers
}

fn parse_server_entry(name: &str, val: &JsonValue, source_label: &str) -> Option<ServerSpec> {
    if !matches!(val, JsonValue::Obj(_)) {
        return None;
    }
    let disabled = val
        .get("disabled")
        .and_then(JsonValue::as_bool)
        .unwrap_or(false);

    let mut reference_mcp: Option<String> = None;
    let mut rust_ahk_arg: Option<String> = None;

    let transport = if let Some(url) = val
        .get("url")
        .or_else(|| val.get("serverUrl"))
        .and_then(JsonValue::as_str)
    {
        let mut headers = Vec::new();
        if let Some(hobj) = val.get("headers").and_then(JsonValue::as_obj) {
            for (k, v) in hobj {
                if let Some(vs) = v.as_str() {
                    headers.push((k.clone(), vs.to_string()));
                }
            }
        }
        TransportSpec::Http {
            url: url.to_string(),
            headers,
        }
    } else if let Some(tcp) = val.get("tcp").and_then(JsonValue::as_str) {
        let has_token = val
            .get("token")
            .and_then(JsonValue::as_str)
            .map(|t| !t.is_empty())
            .unwrap_or(false);
        TransportSpec::Tcp {
            host_port: tcp.to_string(),
            has_token,
        }
    } else if let Some(cmd) = val.get("command").and_then(JsonValue::as_str) {
        let mut args = Vec::new();
        if let Some(arr) = val.get("args").and_then(JsonValue::as_arr) {
            for a in arr {
                if let Some(s) = a.as_str() {
                    args.push(s.to_string());
                }
            }
        }
        for i in 0..args.len() {
            if args[i] == "--rust-ahk" && i + 1 < args.len() {
                rust_ahk_arg = Some(args[i + 1].clone());
            } else if let Some(rest) = args[i].strip_prefix("--rust-ahk=") {
                rust_ahk_arg = Some(rest.to_string());
            }
        }
        let mut env = Vec::new();
        if let Some(eobj) = val.get("env").and_then(JsonValue::as_obj) {
            for (k, v) in eobj {
                if let Some(vs) = v.as_str() {
                    if k == "AHK_REFERENCE_MCP" && !vs.is_empty() {
                        reference_mcp = Some(vs.to_string());
                    }
                    env.push((k.clone(), vs.to_string()));
                }
            }
        }
        let cwd = val.get("cwd").and_then(JsonValue::as_str).map(String::from);
        TransportSpec::Stdio {
            command: cmd.to_string(),
            args,
            env,
            cwd,
        }
    } else if let Some(cmdline) = val.get("commandLine").and_then(JsonValue::as_str) {
        let parts: Vec<String> = cmdline.split_whitespace().map(String::from).collect();
        let command = parts.first().cloned().unwrap_or_default();
        let args = if parts.len() > 1 {
            parts[1..].to_vec()
        } else {
            Vec::new()
        };
        TransportSpec::Stdio {
            command,
            args,
            env: Vec::new(),
            cwd: None,
        }
    } else {
        return None;
    };

    let is_ahk_ecosystem = is_ahk_server(name, &transport, &reference_mcp);
    Some(ServerSpec {
        name: name.to_string(),
        transport,
        disabled,
        is_ahk_ecosystem,
        source: source_label.to_string(),
        reference_mcp,
        rust_ahk_arg,
    })
}

/// Parse `oracles.json` into `LoadedConfig`.
pub fn parse_oracles_json(text: &str, out: &mut LoadedConfig) {
    let Ok(doc) = json::parse(text) else {
        return;
    };
    if let Some(oracles) = doc.get("oracles").and_then(JsonValue::as_obj) {
        for (name, val) in oracles {
            let path = val
                .get("path")
                .and_then(JsonValue::as_str)
                .unwrap_or("")
                .to_string();
            let version = val
                .get("version")
                .and_then(JsonValue::as_str)
                .unwrap_or("")
                .to_string();
            let sha256 = val
                .get("sha256")
                .and_then(JsonValue::as_str)
                .unwrap_or("")
                .to_string();
            out.oracles.push(OracleConfigEntry {
                name: name.clone(),
                path,
                version,
                sha256,
            });
        }
    }
    if let Some(ra) = doc.get("rustAhk").and_then(JsonValue::as_str) {
        if !ra.is_empty() {
            out.rust_ahk_path = Some(ra.to_string());
        }
    }
    if let Some(tp) = doc.get("toolProfile").and_then(JsonValue::as_str) {
        if !tp.is_empty() {
            out.tool_profile = Some(tp.to_string());
        }
    }
    if let Some(ups) = doc
        .get("upstreams")
        .or_else(|| doc.get("mcpServers"))
        .and_then(JsonValue::as_obj)
    {
        for (name, val) in ups {
            if let Some(spec) = parse_server_entry(name, val, "oracles.json") {
                out.upstreams.push(spec);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_mcp_config_and_redacts_secrets() {
        let cfg = r#"{
          "mcpServers": {
            "ahk-rust": {
              "command": "C:\\ahk\\ahk.exe",
              "args": ["--mcp"],
              "env": { "AHK_REFERENCE_MCP": "C:\\ahk-mcp\\bin\\ahk-mcp.exe" }
            },
            "github": {
              "command": "npx",
              "args": ["-y", "@modelcontextprotocol/server-github@latest"],
              "env": { "GITHUB_PERSONAL_ACCESS_TOKEN": "github_pat_SUPER_SECRET_123" }
            },
            "docmost": {
              "serverUrl": "http://192.168.0.10:8088/mcp",
              "headers": { "Authorization": "Bearer super_secret_token" }
            }
          }
        }"#;
        let servers = parse_mcp_config_json(cfg, "mcp_config.json");
        assert_eq!(servers.len(), 3);
        assert!(servers[0].is_ahk_ecosystem);
        assert!(servers[0].reference_mcp.is_some());
        assert!(!servers[1].is_ahk_ecosystem);

        for s in &servers {
            let disp = sanitize_display_target(s);
            assert!(!disp.contains("SUPER_SECRET"));
            assert!(!disp.contains("super_secret_token"));
        }
        assert!(sanitize_display_target(&servers[2]).contains("[auth redacted]"));
    }

    #[test]
    fn parses_oracles_json_fields() {
        let raw = r#"{
          "oracles": {
            "v2": { "path": "C:\\oracles\\v2\\AutoHotkey64.exe", "version": "2.0.33", "sha256": "abc" }
          },
          "rustAhk": "C:\\ahk\\ahk.exe",
          "toolProfile": "compact",
          "upstreams": {
            "fs": { "command": "npx", "args": ["-y", "fs"] }
          }
        }"#;
        let mut loaded = LoadedConfig::default();
        parse_oracles_json(raw, &mut loaded);
        assert_eq!(loaded.oracles.len(), 1);
        assert_eq!(loaded.oracles[0].name, "v2");
        assert_eq!(loaded.rust_ahk_path.as_deref(), Some("C:\\ahk\\ahk.exe"));
        assert_eq!(loaded.tool_profile.as_deref(), Some("compact"));
        assert_eq!(loaded.upstreams.len(), 1);
    }
}
