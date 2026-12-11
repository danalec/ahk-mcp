// SPDX-License-Identifier: Apache-2.0

//! Pure `#![no_std]` MCP JSON-RPC 2.0 protocol helpers and `ahk-mcp` telemetry decoders.

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::json::{self, JsonValue};

pub const PROTOCOL_VERSION: &str = "2025-03-26";

/// Build an MCP `initialize` JSON-RPC 2.0 request line.
pub fn build_initialize_req(id: i64) -> String {
    format!(
        r#"{{"jsonrpc":"2.0","id":{},"method":"initialize","params":{{"protocolVersion":"{}","capabilities":{{}},"clientInfo":{{"name":"ahk-mcp-monitor","version":"0.1.0"}}}}}}"#,
        id, PROTOCOL_VERSION
    )
}

/// Build an MCP `notifications/initialized` notification line.
pub fn build_initialized_notif() -> String {
    String::from(r#"{"jsonrpc":"2.0","method":"notifications/initialized","params":{}}"#)
}

/// Build an MCP `ping` JSON-RPC 2.0 request line.
pub fn build_ping_req(id: i64) -> String {
    format!(r#"{{"jsonrpc":"2.0","id":{},"method":"ping","params":{{}}}}"#, id)
}

/// Build an MCP `tools/list` JSON-RPC 2.0 request line.
pub fn build_tools_list_req(id: i64) -> String {
    format!(
        r#"{{"jsonrpc":"2.0","id":{},"method":"tools/list","params":{{}}}}"#,
        id
    )
}

/// Build an MCP `tools/call` JSON-RPC 2.0 request line with pre-serialized JSON arguments.
pub fn build_tool_call_req(id: i64, name: &str, args_json: &str) -> String {
    let escaped = json::escape_json_str(name);
    format!(
        r#"{{"jsonrpc":"2.0","id":{},"method":"tools/call","params":{{"name":{},"arguments":{}}}}}"#,
        id, escaped, args_json
    )
}

/// Metadata returned by `initialize`.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct InitReply {
    pub protocol_version: String,
    pub server_name: String,
    pub server_version: String,
}

/// Parse one JSON-RPC line looking for a response matching `want_id`.
///
/// Returns `None` if the line is a notification, blank, or belongs to a different request ID.
pub fn parse_rpc_response(line: &str, want_id: i64) -> Option<Result<JsonValue, String>> {
    let trimmed = line.trim();
    if trimmed.is_empty() {
        return None;
    }
    let doc = json::parse(trimmed).ok()?;
    let id = doc.get("id")?.as_i64()?;
    if id != want_id {
        return None;
    }
    if let Some(err) = doc.get("error") {
        let msg = err
            .get("message")
            .and_then(JsonValue::as_str)
            .unwrap_or("JSON-RPC error")
            .to_string();
        return Some(Err(msg));
    }
    if let Some(res) = doc.get("result") {
        return Some(Ok(res.clone()));
    }
    Some(Err(String::from("missing result and error in JSON-RPC reply")))
}

/// Parse a Streamable HTTP SSE (`text/event-stream`) or plain JSON body for `want_id`.
pub fn parse_sse_json_payload(body: &str, want_id: i64) -> Option<Result<JsonValue, String>> {
    let trimmed = body.trim();
    if trimmed.starts_with('{') {
        return parse_rpc_response(trimmed, want_id);
    }
    let mut data_buf = String::new();
    for raw_line in body.lines() {
        let line = raw_line.trim_end_matches('\r');
        if line.is_empty() {
            if !data_buf.is_empty() {
                if let Some(found) = parse_rpc_response(&data_buf, want_id) {
                    return Some(found);
                }
                data_buf.clear();
            }
            continue;
        }
        if let Some(rest) = line.strip_prefix("data:") {
            let chunk = rest.trim_start();
            if !data_buf.is_empty() {
                data_buf.push('\n');
            }
            data_buf.push_str(chunk);
        }
    }
    if !data_buf.is_empty() {
        if let Some(found) = parse_rpc_response(&data_buf, want_id) {
            return Some(found);
        }
    }
    None
}

/// Extract server info and negotiated protocol version from `initialize` result.
pub fn extract_init_reply(result: &JsonValue) -> InitReply {
    let protocol_version = result
        .get("protocolVersion")
        .and_then(JsonValue::as_str)
        .unwrap_or("")
        .to_string();
    let info = result.get("serverInfo");
    let server_name = info
        .and_then(|s| s.get("name"))
        .and_then(JsonValue::as_str)
        .unwrap_or("")
        .to_string();
    let server_version = info
        .and_then(|s| s.get("version"))
        .and_then(JsonValue::as_str)
        .unwrap_or("")
        .to_string();
    InitReply {
        protocol_version,
        server_name,
        server_version,
    }
}

/// Extract tool names from a `tools/list` result.
pub fn extract_tool_names(result: &JsonValue) -> Vec<String> {
    let mut out = Vec::new();
    if let Some(arr) = result.get("tools").and_then(JsonValue::as_arr) {
        for item in arr {
            if let Some(name) = item.get("name").and_then(JsonValue::as_str) {
                out.push(name.to_string());
            }
        }
    }
    out
}

/// Unwrap an MCP `CallToolResult` (`structuredContent` or `content[0].text` JSON).
pub fn unwrap_tool_call_json(call_result: &JsonValue) -> Option<JsonValue> {
    if let Some(sc) = call_result.get("structuredContent") {
        if matches!(sc, JsonValue::Obj(_)) {
            return Some(sc.clone());
        }
    }
    let content = call_result.get("content")?.as_arr()?;
    for item in content {
        if let Some(text) = item.get("text").and_then(JsonValue::as_str) {
            if let Ok(parsed) = json::parse(text) {
                return Some(parsed);
            }
        }
    }
    None
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct OracleInfo {
    pub name: String,
    pub version: String,
    pub bits: i64,
    pub checksum_matched: bool,
    pub is_latest_checksum: bool,
    pub hash_overridden: bool,
    pub sha256: String,
    pub expected_sha256: String,
    pub path: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct UpstreamInfo {
    pub name: String,
    pub connected: bool,
    pub tool_count: usize,
    pub error: String,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct AhkMcpTelemetry {
    pub tool_profile: String,
    pub oracles: Vec<OracleInfo>,
    pub rust_ahk_configured: bool,
    pub rust_ahk_connected: bool,
    pub rust_ahk_mode: String,
    pub rust_ahk_path: String,
    pub rust_ahk_sha256_pinned: bool,
    pub active_debug_sessions: usize,
    pub ghydra_connected: bool,
    pub ghydra_url: String,
    pub ghydra_program: String,
    pub upstreams: Vec<UpstreamInfo>,
}

/// Decode `ahk-mcp`'s `version` tool reply.
pub fn parse_ahk_version_reply(call_result: &JsonValue) -> Option<AhkMcpTelemetry> {
    let payload = unwrap_tool_call_json(call_result)?;
    let mut tel = AhkMcpTelemetry {
        tool_profile: payload
            .get("toolProfile")
            .and_then(JsonValue::as_str)
            .unwrap_or("full")
            .to_string(),
        ..Default::default()
    };

    if let Some(oracles) = payload.get("oracles").and_then(JsonValue::as_obj) {
        for (name, val) in oracles {
            tel.oracles.push(OracleInfo {
                name: name.clone(),
                version: val
                    .get("version")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("")
                    .to_string(),
                bits: val.get("bits").and_then(JsonValue::as_i64).unwrap_or(0),
                checksum_matched: val
                    .get("checksumMatched")
                    .and_then(JsonValue::as_bool)
                    .unwrap_or(false),
                is_latest_checksum: val
                    .get("isLatestChecksum")
                    .and_then(JsonValue::as_bool)
                    .unwrap_or(false),
                hash_overridden: val
                    .get("hashOverridden")
                    .and_then(JsonValue::as_bool)
                    .unwrap_or(false),
                sha256: val
                    .get("sha256")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("")
                    .to_string(),
                expected_sha256: val
                    .get("expectedLatestSha256")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("")
                    .to_string(),
                path: val
                    .get("path")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("")
                    .to_string(),
            });
        }
    }

    if let Some(ra) = payload.get("rustAhk") {
        tel.rust_ahk_configured = ra
            .get("available")
            .or_else(|| ra.get("configured"))
            .and_then(JsonValue::as_bool)
            .unwrap_or(false);
        tel.rust_ahk_connected = ra
            .get("connected")
            .and_then(JsonValue::as_bool)
            .unwrap_or(false);
        tel.rust_ahk_mode = ra
            .get("transport")
            .or_else(|| ra.get("mode"))
            .and_then(JsonValue::as_str)
            .unwrap_or("")
            .to_string();
        tel.rust_ahk_path = ra
            .get("path")
            .or_else(|| ra.get("exePath"))
            .or_else(|| ra.get("endpoint"))
            .and_then(JsonValue::as_str)
            .unwrap_or("")
            .to_string();
    }

    if let Some(sec) = payload.get("security") {
        tel.rust_ahk_sha256_pinned = sec
            .get("rustAhkSha256Pinned")
            .and_then(JsonValue::as_bool)
            .unwrap_or(false);
    }

    Some(tel)
}

/// Decode `ahk-mcp`'s `ghydra_status` reply (also unwrapped when returned via `tool_call`).
pub fn parse_ghydra_status_reply(call_result: &JsonValue) -> Option<(bool, String, String)> {
    let mut payload = unwrap_tool_call_json(call_result)?;
    // `tool_call` in compact profile may wrap the inner reply under `result` or return verbatim.
    if payload.get("connected").is_none() {
        if let Some(inner) = payload.get("result") {
            if let Some(unwrapped) = unwrap_tool_call_json(inner) {
                payload = unwrapped;
            } else if matches!(inner, JsonValue::Obj(_)) {
                payload = inner.clone();
            }
        }
    }
    let connected = payload
        .get("connected")
        .and_then(JsonValue::as_bool)
        .unwrap_or(false);
    let url = payload
        .get("url")
        .and_then(JsonValue::as_str)
        .unwrap_or("")
        .to_string();
    let program = payload
        .get("programName")
        .and_then(JsonValue::as_str)
        .unwrap_or("")
        .to_string();
    Some((connected, url, program))
}

/// Unwrap an `upstream_config` (`action: "list"`) reply into `UpstreamInfo` records.
pub fn parse_upstream_list_reply(call_result: &JsonValue) -> Vec<UpstreamInfo> {
    let Some(mut payload) = unwrap_tool_call_json(call_result) else {
        return Vec::new();
    };
    if payload.get("upstreams").is_none() {
        if let Some(inner) = payload.get("result") {
            if let Some(unwrapped) = unwrap_tool_call_json(inner) {
                payload = unwrapped;
            } else if matches!(inner, JsonValue::Obj(_)) {
                payload = inner.clone();
            }
        }
    }
    let Some(arr) = payload.get("upstreams").and_then(JsonValue::as_arr) else {
        return Vec::new();
    };
    let mut out = Vec::with_capacity(arr.len());
    for item in arr {
        let name = item
            .get("name")
            .and_then(JsonValue::as_str)
            .unwrap_or("")
            .to_string();
        if name.is_empty() {
            continue;
        }
        let connected = item
            .get("connected")
            .and_then(JsonValue::as_bool)
            .unwrap_or(false);
        let tool_count = item
            .get("toolCount")
            .and_then(JsonValue::as_i64)
            .unwrap_or(0)
            .max(0) as usize;
        let error = item
            .get("lastError")
            .or_else(|| item.get("error"))
            .and_then(JsonValue::as_str)
            .unwrap_or("")
            .to_string();
        out.push(UpstreamInfo {
            name,
            connected,
            tool_count,
            error,
        });
    }
    out
}

/// Unwrap a `debug_sessions` reply and return active session count.
pub fn parse_debug_sessions_reply(call_result: &JsonValue) -> usize {
    let Some(mut payload) = unwrap_tool_call_json(call_result) else {
        return 0;
    };
    if payload.get("sessions").is_none() {
        if let Some(inner) = payload.get("result") {
            if let Some(unwrapped) = unwrap_tool_call_json(inner) {
                payload = unwrapped;
            } else if matches!(inner, JsonValue::Obj(_)) {
                payload = inner.clone();
            }
        }
    }
    payload
        .get("sessions")
        .and_then(JsonValue::as_arr)
        .map(|a| a.len())
        .unwrap_or(0)
}

/// Unwrap a `check` tool reply (`{"ok": bool, "error"?: ...}`).
pub fn parse_smoke_check_reply(call_result: &JsonValue) -> Result<bool, String> {
    if call_result.get("isError").and_then(JsonValue::as_bool) == Some(true) {
        let msg = call_result
            .get("content")
            .and_then(JsonValue::as_arr)
            .and_then(|a| a.first())
            .and_then(|x| x.get("text"))
            .and_then(JsonValue::as_str)
            .unwrap_or("tool returned error");
        return Err(msg.to_string());
    }
    let Some(payload) = unwrap_tool_call_json(call_result) else {
        return Err(String::from("unparseable check reply"));
    };
    let ok = payload.get("ok").and_then(JsonValue::as_bool).unwrap_or(false);
    if !ok {
        let err = payload
            .get("error")
            .and_then(JsonValue::as_str)
            .unwrap_or("syntax check failed");
        return Err(err.to_string());
    }
    Ok(true)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_rpc_and_sse_replies() {
        let notif = r#"{"jsonrpc":"2.0","method":"notifications/progress","params":{}}"#;
        assert!(parse_rpc_response(notif, 1).is_none());

        let reply = r#"{"jsonrpc":"2.0","id":1,"result":{"protocolVersion":"2025-03-26","serverInfo":{"name":"ahk-mcp","version":"2.0.0"}}}"#;
        let res = parse_rpc_response(reply, 1).unwrap().unwrap();
        let init = extract_init_reply(&res);
        assert_eq!(init.protocol_version, "2025-03-26");
        assert_eq!(init.server_name, "ahk-mcp");

        let sse = format!("event: message\ndata: {reply}\n\n");
        let sse_res = parse_sse_json_payload(&sse, 1).unwrap().unwrap();
        assert_eq!(extract_init_reply(&sse_res).server_version, "2.0.0");
    }

    #[test]
    fn parses_ahk_mcp_version_and_ghydra_replies() {
        let ver_json = r#"{"content":[{"type":"text","text":"{\"ok\":true,\"toolProfile\":\"compact\",\"oracles\":{\"v2\":{\"version\":\"2.0.33\",\"bits\":64,\"checksumMatched\":true,\"isLatestChecksum\":true,\"path\":\"C:\\\\ahk\\\\AutoHotkey64.exe\"}},\"rustAhk\":{\"configured\":true,\"connected\":false,\"mode\":\"stdio\",\"exePath\":\"C:\\\\ahk.exe\"}}"}]}"#;
        let v = json::parse(ver_json).unwrap();
        let tel = parse_ahk_version_reply(&v).unwrap();
        assert_eq!(tel.tool_profile, "compact");
        assert_eq!(tel.oracles.len(), 1);
        assert_eq!(tel.oracles[0].name, "v2");
        assert!(tel.oracles[0].checksum_matched);
        assert!(tel.rust_ahk_configured);

        let gh_json = r#"{"content":[{"type":"text","text":"{\"ok\":true,\"connected\":true,\"url\":\"http://127.0.0.1:8192\",\"programName\":\"AutoHotkey64.exe\"}"}]}"#;
        let g = json::parse(gh_json).unwrap();
        let (conn, url, prog) = parse_ghydra_status_reply(&g).unwrap();
        assert!(conn);
        assert_eq!(url, "http://127.0.0.1:8192");
        assert_eq!(prog, "AutoHotkey64.exe");
    }
}
