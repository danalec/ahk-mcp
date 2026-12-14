// SPDX-License-Identifier: Apache-2.0

//! Pure `#![no_std]` hit-testing, cursor hints, and tooltips for Full & Mini-Rack modes.

use alloc::format;
use alloc::string::String;

use crate::model::{AppState, NodeKind, PATCHBAY_VIEWPORT, Rect};
use crate::theme::SHADOW_PAD;

// Full-mode header controls (chassis-local coordinates: 0..960, 0..580).
pub const DRAG_BAR_RECT: Rect = Rect::new(10, 2, 526, 44);
pub const BTN_UI_RECT: Rect = Rect::new(540, 13, 35, 24);
pub const BTN_FILTER_RECT: Rect = Rect::new(580, 13, 38, 24);
pub const BTN_PROBE_RECT: Rect = Rect::new(623, 13, 56, 24);
pub const BTN_SMOKE_RECT: Rect = Rect::new(684, 13, 38, 24);
pub const BTN_AUTO_RECT: Rect = Rect::new(727, 13, 44, 24);
pub const BTN_THEME_RECT: Rect = Rect::new(776, 13, 38, 24);
pub const BTN_COMPACT_RECT: Rect = Rect::new(819, 13, 42, 24);
pub const BTN_PIN_RECT: Rect = Rect::new(866, 13, 36, 24);
pub const BTN_CLOSE_RECT: Rect = Rect::new(908, 13, 36, 24);

// Full-mode OLED inspector action buttons (inside inspector y = 474..568).
pub const BTN_TOOLS_RECT: Rect = Rect::new(742, 482, 54, 18);
pub const BTN_TOOLS_PREV_RECT: Rect = Rect::new(800, 482, 18, 18);
pub const BTN_TOOLS_NEXT_RECT: Rect = Rect::new(820, 482, 18, 18);
pub const BTN_COPY_RECT: Rect = Rect::new(844, 482, 46, 18);
pub const BTN_OPEN_RECT: Rect = Rect::new(894, 482, 44, 18);

// Mini-Rack controls (chassis-local coordinates: 0..560, 0..48).
pub const MINI_DRAG_RECT: Rect = Rect::new(6, 2, 344, 44);
pub const MINI_BTN_UI_RECT: Rect = Rect::new(354, 12, 28, 24);
pub const MINI_BTN_PROBE_RECT: Rect = Rect::new(386, 12, 50, 24);
pub const MINI_BTN_EXPAND_RECT: Rect = Rect::new(441, 12, 38, 24);
pub const MINI_BTN_PIN_RECT: Rect = Rect::new(484, 12, 34, 24);
pub const MINI_BTN_CLOSE_RECT: Rect = Rect::new(522, 12, 28, 24);

// Scrollbar track hitbox inside patchbay viewport (model space).
pub const SCROLLBAR_RECT: Rect = Rect::new(620, 78, 14, 376);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HitTarget {
    DragBar,
    UiBtn,
    FilterBtn,
    ProbeAllBtn,
    SmokeBtn,
    AutoBtn,
    ThemeBtn,
    CompactBtn,
    PinBtn,
    CloseBtn,
    CopyBtn,
    OpenBtn,
    ToolsToggleBtn,
    ToolsPrevBtn,
    ToolsNextBtn,
    Scrollbar,
    NodeProbe(usize),
    Node(usize),
}

pub fn hit_test(state: &AppState, mx: i32, my: i32) -> Option<HitTarget> {
    let lx = mx - SHADOW_PAD;
    let ly = my - SHADOW_PAD;

    if state.compact_mode {
        if MINI_BTN_CLOSE_RECT.contains(lx, ly) {
            return Some(HitTarget::CloseBtn);
        }
        if MINI_BTN_PIN_RECT.contains(lx, ly) {
            return Some(HitTarget::PinBtn);
        }
        if MINI_BTN_EXPAND_RECT.contains(lx, ly) {
            return Some(HitTarget::CompactBtn);
        }
        if MINI_BTN_PROBE_RECT.contains(lx, ly) {
            return Some(HitTarget::ProbeAllBtn);
        }
        if MINI_BTN_UI_RECT.contains(lx, ly) {
            return Some(HitTarget::UiBtn);
        }
        if MINI_DRAG_RECT.contains(lx, ly) {
            return Some(HitTarget::DragBar);
        }
        return None;
    }

    if BTN_CLOSE_RECT.contains(lx, ly) {
        return Some(HitTarget::CloseBtn);
    }
    if BTN_PIN_RECT.contains(lx, ly) {
        return Some(HitTarget::PinBtn);
    }
    if BTN_COMPACT_RECT.contains(lx, ly) {
        return Some(HitTarget::CompactBtn);
    }
    if BTN_THEME_RECT.contains(lx, ly) {
        return Some(HitTarget::ThemeBtn);
    }
    if BTN_AUTO_RECT.contains(lx, ly) {
        return Some(HitTarget::AutoBtn);
    }
    if BTN_SMOKE_RECT.contains(lx, ly) {
        return Some(HitTarget::SmokeBtn);
    }
    if BTN_PROBE_RECT.contains(lx, ly) {
        return Some(HitTarget::ProbeAllBtn);
    }
    if BTN_FILTER_RECT.contains(lx, ly) {
        return Some(HitTarget::FilterBtn);
    }
    if BTN_UI_RECT.contains(lx, ly) {
        return Some(HitTarget::UiBtn);
    }
    if DRAG_BAR_RECT.contains(lx, ly) {
        return Some(HitTarget::DragBar);
    }

    if BTN_COPY_RECT.contains(lx, ly) {
        return Some(HitTarget::CopyBtn);
    }
    if BTN_OPEN_RECT.contains(lx, ly) {
        return Some(HitTarget::OpenBtn);
    }
    if BTN_TOOLS_RECT.contains(lx, ly) {
        return Some(HitTarget::ToolsToggleBtn);
    }
    if state.inspector_tools_mode && BTN_TOOLS_PREV_RECT.contains(lx, ly) {
        return Some(HitTarget::ToolsPrevBtn);
    }
    if state.inspector_tools_mode && BTN_TOOLS_NEXT_RECT.contains(lx, ly) {
        return Some(HitTarget::ToolsNextBtn);
    }

    if PATCHBAY_VIEWPORT.contains(lx, ly) {
        if state.max_scroll_y > 0 && SCROLLBAR_RECT.contains(lx, ly) {
            return Some(HitTarget::Scrollbar);
        }
        for (idx, node) in state.nodes.iter().enumerate() {
            if matches!(node.kind, NodeKind::McpServer) {
                let clipped_y = node.rect.y.max(PATCHBAY_VIEWPORT.y);
                let clipped_bottom =
                    (node.rect.y + node.rect.h).min(PATCHBAY_VIEWPORT.y + PATCHBAY_VIEWPORT.h);
                if clipped_y >= clipped_bottom {
                    continue;
                }
                if let Some(btn) = node.probe_btn
                    && btn.contains(lx, ly) {
                        return Some(HitTarget::NodeProbe(idx));
                    }
            }
            if node.rect.contains(lx, ly) {
                return Some(HitTarget::Node(idx));
            }
        }
    }

    None
}

pub fn is_interactive(target: Option<HitTarget>) -> bool {
    !matches!(target, None | Some(HitTarget::DragBar))
}

pub fn tooltip_for(state: &AppState, target: HitTarget) -> Option<String> {
    match target {
        HitTarget::DragBar => None,
        HitTarget::UiBtn => Some(match &state.live_hub {
            Some(hub) if !hub.ui_url.is_empty() => format!(
                "Open Live Inspector UI (:{}){} [U]",
                hub.ui_port,
                if hub.dap_port > 0 {
                    format!(" + DAP :{}", hub.dap_port)
                } else {
                    String::new()
                }
            ),
            _ => String::from("Launch & open Live Inspector Web UI [U]"),
        }),
        HitTarget::FilterBtn => Some(String::from("Filter AHK vs ALL servers [F]")),
        HitTarget::ProbeAllBtn => Some(String::from("Probe MCPs & verify SHA-256 [R/F5]")),
        HitTarget::SmokeBtn => Some(String::from("Run live syntax parity smoke test [S]")),
        HitTarget::AutoBtn => Some(format!(
            "Auto-probe timer: {}s (click to cycle)",
            state.auto_interval_secs
        )),
        HitTarget::ThemeBtn => Some(format!(
            "Theme: {} (L/[t] next, R/[Shift+T] prev)",
            state.theme.display_name()
        )),
        HitTarget::CompactBtn => Some(if state.compact_mode {
            String::from("Expand to full patchbay [M]")
        } else {
            String::from("Collapse to mini-rack bar [M]")
        }),
        HitTarget::PinBtn => Some(String::from("Toggle always-on-top [P]")),
        HitTarget::CloseBtn => Some(String::from("Close monitor [Esc]")),
        HitTarget::CopyBtn => Some(String::from("Copy diagnostics to clipboard [Ctrl+C]")),
        HitTarget::OpenBtn => Some(String::from("Open binary / config folder [O]")),
        HitTarget::ToolsToggleBtn => Some(String::from("Toggle full MCP tools list [Tab]")),
        HitTarget::ToolsPrevBtn => Some(String::from("Previous tools page [Left]")),
        HitTarget::ToolsNextBtn => Some(String::from("Next tools page [Right]")),
        HitTarget::Scrollbar => Some(String::from("Click to jump scroll [Wheel/PgUp/PgDn]")),
        HitTarget::NodeProbe(idx) => state
            .nodes
            .get(idx)
            .map(|n| format!("Ping {} now", n.name)),
        HitTarget::Node(idx) => state.nodes.get(idx).map(|n| match n.kind {
            NodeKind::OracleBank => String::from("B=Binary live | H=SHA-256 hash match"),
            NodeKind::McpServer if n.manual_only => {
                format!("{} [LAZY]: click PING or right-click", n.name)
            }
            NodeKind::McpServer => format!("{} (right-click for actions)", n.name),
            _ => n.name.clone(),
        }),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::{LoadedConfig, parse_mcp_config_json};
    use crate::model::FilterMode;

    #[test]
    fn hit_tests_header_and_nodes() {
        let servers = parse_mcp_config_json(
            r#"{"mcpServers":{"ahk-mcp":{"command":"ahk-mcp.exe","args":[]}}}"#,
            "test",
        );
        let mut state = AppState::new(
            LoadedConfig {
                servers,
                ..Default::default()
            },
            FilterMode::Ahk,
        );
        assert_eq!(
            hit_test(&state, 916 + SHADOW_PAD, 20 + SHADOW_PAD),
            Some(HitTarget::CloseBtn)
        );
        assert_eq!(
            hit_test(&state, 640 + SHADOW_PAD, 20 + SHADOW_PAD),
            Some(HitTarget::ProbeAllBtn)
        );
        assert_eq!(
            hit_test(&state, 550 + SHADOW_PAD, 20 + SHADOW_PAD),
            Some(HitTarget::UiBtn)
        );
        assert_eq!(
            hit_test(&state, 100 + SHADOW_PAD, 20 + SHADOW_PAD),
            Some(HitTarget::DragBar)
        );
        assert_eq!(
            hit_test(&state, 400 + SHADOW_PAD, 100 + SHADOW_PAD),
            Some(HitTarget::Node(1))
        );

        state.toggle_compact();
        assert_eq!(
            hit_test(&state, 365 + SHADOW_PAD, 20 + SHADOW_PAD),
            Some(HitTarget::UiBtn)
        );
        assert_eq!(
            hit_test(&state, 450 + SHADOW_PAD, 20 + SHADOW_PAD),
            Some(HitTarget::CompactBtn)
        );
        state.toggle_compact();
        state.max_scroll_y = 120;
        assert_eq!(
            hit_test(&state, 625 + SHADOW_PAD, 200 + SHADOW_PAD),
            Some(HitTarget::Scrollbar)
        );
    }
}
