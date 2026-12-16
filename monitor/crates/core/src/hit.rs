// SPDX-License-Identifier: Apache-2.0

//! Pure `#![no_std]` hit-testing, cursor hints, and tooltips for Full & Mini-Rack modes.

use alloc::format;
use alloc::string::String;

use crate::model::{
    AppState, MAX_ZOOM_PERCENT, MIN_ZOOM_PERCENT, NodeKind, PATCHBAY_VIEWPORT, Rect,
};
use crate::raster::device_pixels;
use crate::theme::{MINI_HEIGHT, MINI_WIDTH, MODEL_HEIGHT, MODEL_WIDTH, SHADOW_PAD};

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
pub enum ResizeEdge {
    TopLeft,
    Top,
    TopRight,
    Right,
    BottomRight,
    Bottom,
    BottomLeft,
    Left,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CursorKind {
    Arrow,
    Hand,
    SizeNwSe,
    SizeNeSw,
    SizeWe,
    SizeNs,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HitTarget {
    DragBar,
    Resize(ResizeEdge),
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
        if let Some(edge) = hit_resize_edge(state, lx, ly) {
            return Some(HitTarget::Resize(edge));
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
    if let Some(edge) = hit_resize_edge(state, lx, ly) {
        return Some(HitTarget::Resize(edge));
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
                    && btn.contains(lx, ly)
                {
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

pub fn hit_resize_edge(state: &AppState, lx: i32, ly: i32) -> Option<ResizeEdge> {
    let (cw, ch) = if state.compact_mode {
        (MINI_WIDTH, MINI_HEIGHT)
    } else {
        (MODEL_WIDTH, MODEL_HEIGHT)
    };
    let edge_out = 6;
    let edge_in = if state.compact_mode { 5 } else { 6 };
    let corner = if state.compact_mode { 10 } else { 16 };
    if lx < -edge_out || lx > cw + edge_out || ly < -edge_out || ly > ch + edge_out {
        return None;
    }
    if !state.compact_mode && lx >= cw - 18 && ly >= ch - 18 {
        return Some(ResizeEdge::BottomRight);
    }
    let left = lx < edge_in;
    let right = lx >= cw - edge_in;
    let top = ly < edge_in;
    let bottom = ly >= ch - edge_in;
    if !left && !right && !top && !bottom {
        return None;
    }
    if (left && (top || ly < corner)) || (top && lx < corner) {
        return Some(ResizeEdge::TopLeft);
    }
    if (right && (top || ly < corner)) || (top && lx >= cw - corner) {
        return Some(ResizeEdge::TopRight);
    }
    if (left && (bottom || ly >= ch - corner)) || (bottom && lx < corner) {
        return Some(ResizeEdge::BottomLeft);
    }
    if (right && (bottom || ly >= ch - corner)) || (bottom && lx >= cw - corner) {
        return Some(ResizeEdge::BottomRight);
    }
    if left {
        Some(ResizeEdge::Left)
    } else if right {
        Some(ResizeEdge::Right)
    } else if top {
        Some(ResizeEdge::Top)
    } else {
        Some(ResizeEdge::Bottom)
    }
}

pub fn cursor_for(target: Option<HitTarget>) -> CursorKind {
    match target {
        None | Some(HitTarget::DragBar) => CursorKind::Arrow,
        Some(HitTarget::Resize(ResizeEdge::TopLeft | ResizeEdge::BottomRight)) => {
            CursorKind::SizeNwSe
        }
        Some(HitTarget::Resize(ResizeEdge::TopRight | ResizeEdge::BottomLeft)) => {
            CursorKind::SizeNeSw
        }
        Some(HitTarget::Resize(ResizeEdge::Left | ResizeEdge::Right)) => CursorKind::SizeWe,
        Some(HitTarget::Resize(ResizeEdge::Top | ResizeEdge::Bottom)) => CursorKind::SizeNs,
        _ => CursorKind::Hand,
    }
}

pub fn is_interactive(target: Option<HitTarget>) -> bool {
    !matches!(target, None | Some(HitTarget::DragBar))
}

#[allow(clippy::too_many_arguments)]
pub fn compute_resize(
    edge: ResizeEdge,
    start_rect: (i32, i32, i32, i32),
    start_zoom: u32,
    dx: i32,
    dy: i32,
    model_w: i32,
    model_h: i32,
    screen_scale: u32,
    max_dev_w: i32,
    max_dev_h: i32,
) -> (u32, i32, i32, i32, i32) {
    let start_w = (start_rect.2 - start_rect.0).max(1);
    let start_h = (start_rect.3 - start_rect.1).max(1);
    let screen_scale = screen_scale.max(50);

    let has_left = matches!(
        edge,
        ResizeEdge::Left | ResizeEdge::TopLeft | ResizeEdge::BottomLeft
    );
    let has_right = matches!(
        edge,
        ResizeEdge::Right | ResizeEdge::TopRight | ResizeEdge::BottomRight
    );
    let has_top = matches!(
        edge,
        ResizeEdge::Top | ResizeEdge::TopLeft | ResizeEdge::TopRight
    );
    let has_bottom = matches!(
        edge,
        ResizeEdge::Bottom | ResizeEdge::BottomLeft | ResizeEdge::BottomRight
    );

    let target_w = if has_right {
        start_w + dx
    } else if has_left {
        start_w - dx
    } else {
        start_w
    };
    let target_h = if has_bottom {
        start_h + dy
    } else if has_top {
        start_h - dy
    } else {
        start_h
    };

    let base_w = i64::from(model_w.max(1)) * i64::from(screen_scale);
    let base_h = i64::from(model_h.max(1)) * i64::from(screen_scale);
    let zw = ((i64::from(target_w.max(1)) * 10_000 + base_w / 2) / base_w) as i32;
    let zh = ((i64::from(target_h.max(1)) * 10_000 + base_h / 2) / base_h) as i32;

    let sz = start_zoom as i32;
    let raw_zoom = match (has_left || has_right, has_top || has_bottom) {
        (true, false) => zw,
        (false, true) => zh,
        (true, true) => {
            if (zw - sz).abs() >= (zh - sz).abs() {
                zw
            } else {
                zh
            }
        }
        (false, false) => sz,
    };

    let mut new_zoom = (raw_zoom.max(0) as u32).clamp(MIN_ZOOM_PERCENT, MAX_ZOOM_PERCENT);
    if max_dev_w > 0 && max_dev_h > 0 {
        while new_zoom > MIN_ZOOM_PERCENT {
            let eff = (screen_scale * new_zoom + 50) / 100;
            let dw = device_pixels(model_w.max(1) as u32, eff) as i32;
            let dh = device_pixels(model_h.max(1) as u32, eff) as i32;
            if dw <= max_dev_w && dh <= max_dev_h {
                break;
            }
            new_zoom -= 1;
        }
    }

    let new_eff = (screen_scale * new_zoom + 50) / 100;
    let new_dev_w = device_pixels(model_w.max(1) as u32, new_eff) as i32;
    let new_dev_h = device_pixels(model_h.max(1) as u32, new_eff) as i32;

    let nx = if has_left {
        start_rect.2 - new_dev_w
    } else {
        start_rect.0
    };
    let ny = if has_top {
        start_rect.3 - new_dev_h
    } else {
        start_rect.1
    };

    (new_zoom, nx, ny, new_dev_w, new_dev_h)
}

pub fn tooltip_for(state: &AppState, target: HitTarget) -> Option<String> {
    match target {
        HitTarget::DragBar => None,
        HitTarget::Resize(_) => Some(format!(
            "Drag to resize ({}%) · double-click to reset 100%",
            state.zoom_percent
        )),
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
        HitTarget::NodeProbe(idx) => state.nodes.get(idx).map(|n| format!("Ping {} now", n.name)),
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

    #[test]
    fn hit_tests_all_eight_resize_edges_and_preserves_buttons() {
        let mut state = AppState::new(LoadedConfig::default(), FilterMode::Ahk);

        // Full mode: all 8 edges & corners
        assert_eq!(
            hit_test(&state, 2 + SHADOW_PAD, 2 + SHADOW_PAD),
            Some(HitTarget::Resize(ResizeEdge::TopLeft))
        );
        assert_eq!(
            hit_test(&state, 300 + SHADOW_PAD, 1 + SHADOW_PAD),
            Some(HitTarget::Resize(ResizeEdge::Top))
        );
        assert_eq!(
            hit_test(&state, 958 + SHADOW_PAD, 2 + SHADOW_PAD),
            Some(HitTarget::Resize(ResizeEdge::TopRight))
        );
        assert_eq!(
            hit_test(&state, 958 + SHADOW_PAD, 300 + SHADOW_PAD),
            Some(HitTarget::Resize(ResizeEdge::Right))
        );
        assert_eq!(
            hit_test(&state, 952 + SHADOW_PAD, 572 + SHADOW_PAD),
            Some(HitTarget::Resize(ResizeEdge::BottomRight))
        );
        assert_eq!(
            hit_test(&state, 480 + SHADOW_PAD, 578 + SHADOW_PAD),
            Some(HitTarget::Resize(ResizeEdge::Bottom))
        );
        assert_eq!(
            hit_test(&state, 2 + SHADOW_PAD, 578 + SHADOW_PAD),
            Some(HitTarget::Resize(ResizeEdge::BottomLeft))
        );
        assert_eq!(
            hit_test(&state, 2 + SHADOW_PAD, 300 + SHADOW_PAD),
            Some(HitTarget::Resize(ResizeEdge::Left))
        );
        // Header buttons stay clickable inside border area
        assert_eq!(
            hit_test(&state, 916 + SHADOW_PAD, 20 + SHADOW_PAD),
            Some(HitTarget::CloseBtn)
        );

        // Mini-Rack mode corners & button precedence
        state.toggle_compact();
        assert_eq!(
            hit_test(&state, 558 + SHADOW_PAD, 46 + SHADOW_PAD),
            Some(HitTarget::Resize(ResizeEdge::BottomRight))
        );
        assert_eq!(
            hit_test(&state, 530 + SHADOW_PAD, 20 + SHADOW_PAD),
            Some(HitTarget::CloseBtn)
        );

        assert_eq!(
            cursor_for(Some(HitTarget::Resize(ResizeEdge::TopLeft))),
            CursorKind::SizeNwSe
        );
        assert_eq!(
            cursor_for(Some(HitTarget::Resize(ResizeEdge::TopRight))),
            CursorKind::SizeNeSw
        );
        assert_eq!(
            cursor_for(Some(HitTarget::Resize(ResizeEdge::Left))),
            CursorKind::SizeWe
        );
        assert_eq!(
            cursor_for(Some(HitTarget::Resize(ResizeEdge::Bottom))),
            CursorKind::SizeNs
        );
        assert_eq!(cursor_for(Some(HitTarget::DragBar)), CursorKind::Arrow);
    }

    #[test]
    fn compute_resize_preserves_opposite_anchor_and_clamps_bounds() {
        // Drag BottomRight +200px wide: keeps left/top fixed, scales proportionally.
        let (zp, nx, ny, dw, dh) = compute_resize(
            ResizeEdge::BottomRight,
            (100, 50, 1084, 654),
            100,
            197,
            0,
            984,
            604,
            100,
            1920,
            1040,
        );
        assert_eq!((nx, ny), (100, 50));
        assert_eq!(zp, 120);
        assert_eq!((dw, dh), (1181, 725));

        // Drag TopLeft outward (-197px, -120px): anchors bottom-right (1084, 654).
        let (zp2, nx2, ny2, dw2, dh2) = compute_resize(
            ResizeEdge::TopLeft,
            (100, 50, 1084, 654),
            100,
            -197,
            0,
            984,
            604,
            100,
            1920,
            1040,
        );
        assert_eq!(zp2, 120);
        assert_eq!(nx2 + dw2, 1084);
        assert_eq!(ny2 + dh2, 654);

        // Extreme shrink / grow clamps cleanly within MIN_ZOOM_PERCENT..=MAX_ZOOM_PERCENT and screen work area.
        let (z_min, _, _, _, _) = compute_resize(
            ResizeEdge::Right,
            (100, 50, 1084, 654),
            100,
            -900,
            0,
            984,
            604,
            100,
            1920,
            1040,
        );
        assert_eq!(z_min, MIN_ZOOM_PERCENT);

        let (z_max, _, _, dw_max, dh_max) = compute_resize(
            ResizeEdge::BottomRight,
            (0, 0, 984, 604),
            100,
            2000,
            2000,
            984,
            604,
            100,
            1600,
            900,
        );
        assert!(z_max <= MAX_ZOOM_PERCENT);
        assert!(dw_max <= 1600);
        assert!(dh_max <= 900);
    }
}
