// SPDX-License-Identifier: Apache-2.0

//! Full & Mini-Rack VST hardware patchbay frame renderer (`#![no_std]`).

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

use crate::font::{draw_text, draw_text_clipped, draw_text_elided, measure_text};
use crate::hit::{
    BTN_AUTO_RECT, BTN_CLOSE_RECT, BTN_COMPACT_RECT, BTN_COPY_RECT, BTN_FILTER_RECT, BTN_OPEN_RECT,
    BTN_PIN_RECT, BTN_PROBE_RECT, BTN_SMOKE_RECT, BTN_THEME_RECT, BTN_TOOLS_NEXT_RECT,
    BTN_TOOLS_PREV_RECT, BTN_TOOLS_RECT, BTN_UI_RECT, HitTarget, MINI_BTN_CLOSE_RECT,
    MINI_BTN_EXPAND_RECT, MINI_BTN_PIN_RECT, MINI_BTN_PROBE_RECT, MINI_BTN_UI_RECT, tooltip_for,
};
use crate::model::{
    AppState, CableKind, FilterMode, HashMatchState, NodeKind, PATCHBAY_VIEWPORT, ParityState,
    RackNode, Rect, SemaphoreState,
};
use crate::raster::Surface;
use crate::theme::{
    self, CHASSIS_RADIUS, MINI_HEIGHT, MINI_WIDTH, MODEL_HEIGHT, MODEL_WIDTH, Palette, SHADOW_PAD,
    with_alpha,
};

/// Render either the Full patchbay or Mini-Rack toolbar frame into `surface`.
pub fn render_frame(surface: &mut Surface, state: &AppState, tick: u32) {
    let pal = theme::palette(state.theme);
    surface.clear_clip();
    surface.set_origin(0, 0);
    surface.clear(0x00_00_00_00);

    let (cw, ch) = if state.compact_mode {
        (MINI_WIDTH, MINI_HEIGHT)
    } else {
        (MODEL_WIDTH, MODEL_HEIGHT)
    };

    let hud = state.theme.is_tactical_hud();
    let chassis_r = if hud { 2 } else { CHASSIS_RADIUS };

    // Soft outer drop shadow in the SHADOW_PAD margin
    surface.draw_drop_shadow(SHADOW_PAD, SHADOW_PAD, cw, ch, chassis_r, 10, 145);

    // Shift origin to chassis top-left
    surface.set_origin(SHADOW_PAD, SHADOW_PAD);

    // Brushed aluminum gradient chassis
    surface.fill_round_rect_brushed(
        0,
        0,
        cw,
        ch,
        chassis_r,
        pal.chassis_top,
        pal.chassis_bot,
        state.chassis_alpha,
    );
    surface.stroke_round_rect(0, 0, cw, ch, chassis_r, 1, pal.chassis_border);
    surface.hline(
        if hud { 2 } else { 16 },
        cw - if hud { 2 } else { 16 },
        1,
        pal.chassis_specular,
    );
    if state.alert_flash_ticks > 0 && (state.alert_flash_ticks / 4).is_multiple_of(2) {
        surface.stroke_round_rect(
            1,
            1,
            cw - 2,
            ch - 2,
            chassis_r.saturating_sub(1),
            2,
            pal.sem_red,
        );
    }

    if state.compact_mode {
        render_mini_rack(surface, state, &pal, tick);
    } else {
        render_header(surface, state, &pal, tick);
        render_patchbay_well(surface, state, &pal, tick);
        render_inspector(surface, state, &pal);
    }

    render_resize_grip(surface, state, cw, ch, &pal);

    if hud {
        surface.draw_scanlines(1, 1, cw - 2, ch - 2, 0x18_00_00_00);
    }

    // Transient feedback toast (e.g. "COPIED DIAGNOSTICS")
    if !state.toast_text.is_empty() && state.toast_ticks > 0 {
        let tw = measure_text(&state.toast_text, 1) + 20;
        let tx = (cw - tw) / 2;
        let ty = if state.compact_mode { 12 } else { 442 };
        surface.fill_round_rect(tx, ty, tw, 20, 6, pal.oled_bg);
        surface.stroke_round_rect(tx, ty, tw, 20, 6, 1, pal.card_selected);
        draw_text(
            surface,
            tx + 10,
            ty + 7,
            &state.toast_text,
            pal.text_oled,
            1,
        );
    }

    // Floating tooltip when hovering interactive controls
    if let (Some(hit), Some((mx, my))) = (state.hovered_hit, state.hover_pos)
        && let Some(tip) = tooltip_for(state, hit)
    {
        surface.draw_tooltip(mx - SHADOW_PAD, my - SHADOW_PAD, cw, ch, &tip, &pal);
    }

    surface.set_origin(0, 0);
}

fn render_resize_grip(surface: &mut Surface, state: &AppState, cw: i32, ch: i32, pal: &Palette) {
    let active = matches!(state.hovered_hit, Some(HitTarget::Resize(_)));
    let col = if active {
        pal.card_selected
    } else {
        with_alpha(pal.text_dim, 160)
    };
    let dots: &[(i32, i32)] = if state.compact_mode {
        &[(cw - 5, ch - 5), (cw - 9, ch - 5), (cw - 5, ch - 9)]
    } else {
        &[
            (cw - 6, ch - 6),
            (cw - 10, ch - 6),
            (cw - 14, ch - 6),
            (cw - 6, ch - 10),
            (cw - 10, ch - 10),
            (cw - 6, ch - 14),
        ]
    };
    for &(dx, dy) in dots {
        surface.fill_rect(dx, dy, 2, 2, col);
    }
}

fn render_mini_rack(surface: &mut Surface, state: &AppState, pal: &Palette, tick: u32) {
    let hud = state.theme.is_tactical_hud();
    let rad5 = if hud { 0 } else { 5 };
    if hud {
        surface.draw_hazard_stripes(240, 2, 80, 5, 0xFF_EA_A6_26, 0xFF_47_19_0D, 5);
        surface.stroke_round_rect(240, 2, 80, 5, 0, 1, pal.card_bezel);
    } else {
        surface.fill_round_rect(250, 3, 60, 3, 1, pal.card_bezel);
    }

    let master_state = if state.probing_active {
        SemaphoreState::Probing
    } else if state.count_err > 0 {
        SemaphoreState::Error
    } else if state.count_warn > 0 {
        SemaphoreState::Degraded
    } else if state.count_ok > 0 {
        SemaphoreState::Ok
    } else {
        SemaphoreState::Idle
    };
    let lit = !matches!(
        master_state,
        SemaphoreState::Idle | SemaphoreState::Disabled
    );
    let pulse = matches!(master_state, SemaphoreState::Probing);
    surface.draw_led_jewel(20, 24, 6, master_state.color_in(pal), lit, pulse, pal, tick);

    draw_text(
        surface,
        34,
        13,
        "AHK-MCP",
        if hud { pal.text_oled } else { pal.text_primary },
        1,
    );
    let sum = format!(
        "{}/{} OK",
        state.count_ok,
        state.count_ok + state.count_warn + state.count_err + state.count_off
    );
    draw_text(surface, 34, 27, &sum, master_state.color_in(pal), 1);

    // Binary Hash LED pill
    let htxt = if state.hash_total > 0 {
        if state.hash_mismatched > 0 {
            format!("SHA:{}!", state.hash_mismatched)
        } else {
            format!("SHA:{}/{}", state.hash_matched, state.hash_total)
        }
    } else {
        format!("SHA:{}", state.hash_state.label())
    };
    let h_lit = !matches!(state.hash_state, HashMatchState::Unknown);
    let h_pulse = matches!(state.hash_state, HashMatchState::Checking);
    let hw = measure_text(&htxt, 1) + 24;
    surface.fill_round_rect(94, 13, hw, 22, rad5, pal.oled_bg);
    surface.stroke_round_rect(
        94,
        13,
        hw,
        22,
        rad5,
        1,
        if h_lit {
            with_alpha(state.hash_state.color_in(pal), 140)
        } else {
            pal.well_border
        },
    );
    surface.draw_led_jewel(
        104,
        24,
        4,
        state.hash_state.color_in(pal),
        h_lit,
        h_pulse,
        pal,
        tick,
    );
    draw_text(surface, 113, 21, &htxt, pal.text_primary, 1);

    // Parity LED pill
    let p_x = 94 + hw + 6;
    let ptxt = format!("PAR:{}", state.parity_state.label());
    let pw = measure_text(&ptxt, 1) + 24;
    let p_lit = !matches!(state.parity_state, ParityState::Unknown);
    let p_pulse = matches!(state.parity_state, ParityState::Running);
    surface.fill_round_rect(p_x, 13, pw, 22, rad5, pal.oled_bg);
    surface.stroke_round_rect(
        p_x,
        13,
        pw,
        22,
        rad5,
        1,
        if p_lit {
            with_alpha(state.parity_state.color_in(pal), 140)
        } else {
            pal.well_border
        },
    );
    surface.draw_led_jewel(
        p_x + 10,
        24,
        4,
        state.parity_state.color_in(pal),
        p_lit,
        p_pulse,
        pal,
        tick,
    );
    draw_text(surface, p_x + 19, 21, &ptxt, pal.text_primary, 1);

    // Mini sparkline if room remains before MINI_BTN_UI_RECT (x = 354)
    let sp_x = p_x + pw + 8;
    let sp_w = MINI_BTN_UI_RECT.x - sp_x - 8;
    if sp_w >= 40 {
        surface.draw_sparkline(
            sp_x,
            10,
            sp_w,
            28,
            &state.host_rtt_history,
            pal.signal_cyan,
            with_alpha(pal.signal_cyan, 45),
            pal.oled_bg,
            pal.well_border,
        );
    }

    let ui_live = state
        .live_hub
        .as_ref()
        .is_some_and(|h| !h.ui_url.is_empty());
    draw_button(
        surface,
        MINI_BTN_UI_RECT,
        "UI",
        matches!(state.hovered_hit, Some(HitTarget::UiBtn)),
        ui_live,
        hud,
        pal,
    );
    draw_button(
        surface,
        MINI_BTN_PROBE_RECT,
        if state.probing_active { "..." } else { "PROBE" },
        matches!(state.hovered_hit, Some(HitTarget::ProbeAllBtn)),
        state.probing_active,
        hud,
        pal,
    );
    draw_button(
        surface,
        MINI_BTN_EXPAND_RECT,
        "EXP",
        matches!(state.hovered_hit, Some(HitTarget::CompactBtn)),
        false,
        hud,
        pal,
    );
    draw_button(
        surface,
        MINI_BTN_PIN_RECT,
        "PIN",
        matches!(state.hovered_hit, Some(HitTarget::PinBtn)),
        state.pinned,
        hud,
        pal,
    );
    draw_close_btn(surface, MINI_BTN_CLOSE_RECT, state.hovered_hit, hud, pal);
}

fn render_header(surface: &mut Surface, state: &AppState, pal: &Palette, tick: u32) {
    let hud = state.theme.is_tactical_hud();
    let rad6 = if hud { 0 } else { 6 };

    // Drag grip bar / Evangelion diagonal hazard strip
    if hud {
        surface.draw_hazard_stripes(424, 4, 112, 6, 0xFF_EA_A6_26, 0xFF_47_19_0D, 5);
        surface.stroke_round_rect(424, 4, 112, 6, 0, 1, pal.card_bezel);
        surface.hline(12, MODEL_WIDTH - 12, 46, pal.chassis_border);
    } else {
        surface.fill_round_rect(440, 5, 80, 4, 2, pal.card_bezel);
    }

    // Brand Title
    draw_text(
        surface,
        18,
        17,
        "AHK-MCP",
        if hud { pal.text_oled } else { pal.text_primary },
        2,
    );

    // Semaphore status pills
    let mut px = 114;
    let pills = [
        (pal.sem_green, "OK", state.count_ok),
        (pal.sem_amber, "WRN", state.count_warn),
        (pal.sem_red, "ERR", state.count_err),
        (pal.sem_off, "OFF", state.count_off),
    ];
    for (col, label, count) in pills {
        let txt = format!("{label}:{count}");
        let pw = measure_text(&txt, 1) + 20;
        surface.fill_round_rect(px, 14, pw, 22, rad6, pal.oled_bg);
        surface.stroke_round_rect(px, 14, pw, 22, rad6, 1, pal.well_border);
        surface.fill_circle(px + 8, 25, 3, col);
        draw_text(surface, px + 14, 22, &txt, pal.text_secondary, 1);
        px += pw + 5;
    }

    // Binary SHA-256 hash-match LED pill
    let hash_txt = if state.hash_total > 0 {
        if state.hash_mismatched > 0 {
            format!("HASH:{}!", state.hash_mismatched)
        } else {
            format!("HASH:{}/{}", state.hash_matched, state.hash_total)
        }
    } else {
        format!("HASH:{}", state.hash_state.label())
    };
    let hpw = measure_text(&hash_txt, 1) + 24;
    let h_lit = !matches!(state.hash_state, HashMatchState::Unknown);
    let h_pulse = matches!(state.hash_state, HashMatchState::Checking);
    let h_border = if h_lit {
        with_alpha(state.hash_state.color_in(pal), 145)
    } else {
        pal.well_border
    };
    surface.fill_round_rect(px, 14, hpw, 22, rad6, pal.oled_bg);
    surface.stroke_round_rect(px, 14, hpw, 22, rad6, 1, h_border);
    surface.draw_led_jewel(
        px + 10,
        25,
        4,
        state.hash_state.color_in(pal),
        h_lit,
        h_pulse,
        pal,
        tick,
    );
    draw_text(surface, px + 19, 22, &hash_txt, pal.text_primary, 1);
    px += hpw + 5;

    // Parity smoke LED pill
    let par_txt = format!("PAR:{}", state.parity_state.label());
    let ppw = measure_text(&par_txt, 1) + 24;
    let p_lit = !matches!(state.parity_state, ParityState::Unknown);
    let p_pulse = matches!(state.parity_state, ParityState::Running);
    let p_border = if p_lit {
        with_alpha(state.parity_state.color_in(pal), 145)
    } else {
        pal.well_border
    };
    surface.fill_round_rect(px, 14, ppw, 22, rad6, pal.oled_bg);
    surface.stroke_round_rect(px, 14, ppw, 22, rad6, 1, p_border);
    surface.draw_led_jewel(
        px + 10,
        25,
        4,
        state.parity_state.color_in(pal),
        p_lit,
        p_pulse,
        pal,
        tick,
    );
    draw_text(surface, px + 19, 22, &par_txt, pal.text_primary, 1);

    // Hardware control buttons
    let ui_live = state
        .live_hub
        .as_ref()
        .is_some_and(|h| !h.ui_url.is_empty());
    draw_button(
        surface,
        BTN_UI_RECT,
        "UI",
        matches!(state.hovered_hit, Some(HitTarget::UiBtn)),
        ui_live,
        hud,
        pal,
    );
    if ui_live {
        surface.fill_circle(
            BTN_UI_RECT.x + 6,
            BTN_UI_RECT.y + BTN_UI_RECT.h / 2,
            2,
            pal.sem_green,
        );
    }
    let filter_txt = match state.filter {
        FilterMode::Ahk => "AHK",
        FilterMode::All => "ALL",
    };
    draw_button(
        surface,
        BTN_FILTER_RECT,
        filter_txt,
        matches!(state.hovered_hit, Some(HitTarget::FilterBtn)),
        matches!(state.filter, FilterMode::All),
        hud,
        pal,
    );
    draw_button(
        surface,
        BTN_PROBE_RECT,
        if state.probing_active {
            "PROBING"
        } else {
            "PROBE"
        },
        matches!(state.hovered_hit, Some(HitTarget::ProbeAllBtn)),
        state.probing_active,
        hud,
        pal,
    );
    draw_button(
        surface,
        BTN_SMOKE_RECT,
        "SMK",
        matches!(state.hovered_hit, Some(HitTarget::SmokeBtn)),
        matches!(state.parity_state, ParityState::Running),
        hud,
        pal,
    );
    let auto_lbl = if state.auto_interval_secs == 0 {
        String::from("MAN")
    } else {
        format!("{}s", state.auto_interval_secs)
    };
    draw_button(
        surface,
        BTN_AUTO_RECT,
        &auto_lbl,
        matches!(state.hovered_hit, Some(HitTarget::AutoBtn)),
        state.auto_interval_secs > 0,
        hud,
        pal,
    );
    draw_button(
        surface,
        BTN_THEME_RECT,
        state.theme.short_label(),
        matches!(state.hovered_hit, Some(HitTarget::ThemeBtn)),
        false,
        hud,
        pal,
    );
    draw_button(
        surface,
        BTN_COMPACT_RECT,
        "MINI",
        matches!(state.hovered_hit, Some(HitTarget::CompactBtn)),
        false,
        hud,
        pal,
    );
    draw_button(
        surface,
        BTN_PIN_RECT,
        "PIN",
        matches!(state.hovered_hit, Some(HitTarget::PinBtn)),
        state.pinned,
        hud,
        pal,
    );
    draw_close_btn(surface, BTN_CLOSE_RECT, state.hovered_hit, hud, pal);
}

fn draw_close_btn(
    surface: &mut Surface,
    r: Rect,
    hovered_hit: Option<HitTarget>,
    sharp: bool,
    pal: &Palette,
) {
    let close_hover = matches!(hovered_hit, Some(HitTarget::CloseBtn));
    let close_bg = if close_hover {
        pal.btn_close_hover
    } else {
        pal.btn_bg
    };
    let rad = if sharp { 0 } else { 5 };
    surface.fill_round_rect(r.x, r.y, r.w, r.h, rad, close_bg);
    surface.stroke_round_rect(r.x, r.y, r.w, r.h, rad, 1, pal.card_bezel);
    let xw = measure_text("X", 1);
    draw_text(
        surface,
        r.x + (r.w - xw) / 2,
        r.y + 9,
        "X",
        pal.text_primary,
        1,
    );
}

fn draw_button(
    surface: &mut Surface,
    r: Rect,
    label: &str,
    hovered: bool,
    active: bool,
    sharp: bool,
    pal: &Palette,
) {
    let bg = if active {
        pal.btn_active_bg
    } else if hovered {
        pal.btn_bg_hover
    } else {
        pal.btn_bg
    };
    let border = if active {
        pal.btn_active_border
    } else {
        pal.card_bezel
    };
    let rad = if sharp { 0 } else { 5 };
    surface.fill_round_rect(r.x, r.y, r.w, r.h, rad, bg);
    surface.stroke_round_rect(r.x, r.y, r.w, r.h, rad, 1, border);
    let tw = measure_text(label, 1);
    let tc = if active {
        pal.text_primary
    } else {
        pal.text_secondary
    };
    draw_text(surface, r.x + (r.w - tw) / 2, r.y + 9, label, tc, 1);
}

fn render_patchbay_well(surface: &mut Surface, state: &AppState, pal: &Palette, tick: u32) {
    let well_r = if state.theme.is_tactical_hud() { 0 } else { 8 };
    surface.fill_round_rect(12, 50, 936, 416, well_r, pal.well_bg);
    surface.stroke_round_rect(12, 50, 936, 416, well_r, 1, pal.well_border);

    for gy in (68..458).step_by(20) {
        for gx in (24..940).step_by(24) {
            surface.fill_rect(gx, gy, 1, 1, pal.well_dot);
        }
    }

    draw_text(surface, 26, 58, "INPUT BUS", pal.text_dim, 1);
    draw_text(surface, 306, 58, "MCP SERVERS (JSON-RPC)", pal.text_dim, 1);
    draw_text(
        surface,
        688,
        58,
        "TARGET RUNTIMES & BRIDGES",
        pal.text_dim,
        1,
    );

    surface.set_clip(PATCHBAY_VIEWPORT);

    let focus_node = state.hovered_node.or(state.selected_node);

    // Pass 1: background cables
    for cable in &state.cables {
        let is_focused = focus_node == Some(cable.src_node) || focus_node == Some(cable.dst_node);
        if !is_focused {
            draw_single_cable(surface, state, cable, false, pal, tick);
        }
    }

    // Pass 2: focused cables on top with midpoint label pills
    let mut mid_labels: Vec<(i32, i32, String, u32)> = Vec::new();
    for cable in &state.cables {
        let is_focused = focus_node == Some(cable.src_node) || focus_node == Some(cable.dst_node);
        if is_focused
            && let Some((mx, my, col)) = draw_single_cable(surface, state, cable, true, pal, tick)
            && !cable.label.is_empty()
        {
            mid_labels.push((mx, my, cable.label.clone(), col));
        }
    }

    // Rack nodes
    for (idx, node) in state.nodes.iter().enumerate() {
        let hovered = state.hovered_node == Some(idx);
        let selected = state.selected_node == Some(idx);
        render_rack_node(surface, state, node, hovered, selected, idx, pal, tick);
    }

    // Draw focused cable midpoint labels cleanly above nodes/cables
    if state.hovered_node.is_some() {
        for (mx, my, lbl, col) in mid_labels {
            let lw = measure_text(&lbl, 1) + 10;
            let lx = mx - lw / 2;
            let ly = my - 7;
            surface.fill_round_rect(lx, ly, lw, 13, 3, pal.oled_bg);
            surface.stroke_round_rect(lx, ly, lw, 13, 3, 1, with_alpha(col, 180));
            draw_text_clipped(
                surface,
                lx + 5,
                ly + 3,
                &lbl,
                col,
                1,
                Some(PATCHBAY_VIEWPORT),
            );
        }
    }

    // Scrollbar indicator on Col 1
    if state.max_scroll_y > 0 {
        let track_x = 626;
        let track_y = 78;
        let track_h = 376;
        surface.fill_round_rect(track_x, track_y, 4, track_h, 2, pal.well_bg);
        let thumb_h = (track_h * track_h / (track_h + state.max_scroll_y)).max(28);
        let thumb_y = track_y + ((track_h - thumb_h) * state.scroll_y) / state.max_scroll_y;
        surface.fill_round_rect(track_x, thumb_y, 4, thumb_h, 2, pal.card_rivet);
    }

    surface.clear_clip();
}

fn draw_single_cable(
    surface: &mut Surface,
    state: &AppState,
    cable: &crate::model::PatchCable,
    emphasized: bool,
    pal: &Palette,
    tick: u32,
) -> Option<(i32, i32, u32)> {
    let src = state.nodes.get(cable.src_node)?;
    let dst = state.nodes.get(cable.dst_node)?;
    let sj = src.out_jacks.get(cable.src_jack)?;
    let dj = dst.in_jacks.get(cable.dst_jack)?;

    let color = match (cable.state, cable.kind) {
        (SemaphoreState::Error, _) => pal.sem_red,
        (SemaphoreState::Disabled, _) => pal.sem_off,
        (SemaphoreState::Probing | SemaphoreState::Degraded, _) => pal.sem_amber,
        (SemaphoreState::Ok, CableKind::PeerBridge) => pal.peer_violet,
        (SemaphoreState::Ok, CableKind::RestBridge) => pal.rest_gold,
        (SemaphoreState::Ok, CableKind::Upstream) => pal.upstream_teal,
        (SemaphoreState::Ok, _) => pal.sem_green,
        (SemaphoreState::Idle, CableKind::PeerBridge) => with_alpha(pal.peer_violet, 145),
        (SemaphoreState::Idle, CableKind::Upstream) => with_alpha(pal.upstream_teal, 145),
        (SemaphoreState::Idle, _) => with_alpha(pal.signal_cyan, 130),
    };

    let dashed = matches!(cable.state, SemaphoreState::Error);
    let animated = matches!(cable.state, SemaphoreState::Ok | SemaphoreState::Probing);

    let (mx, my) = surface.draw_patch_cable(
        sj.x,
        sj.y,
        dj.x,
        dj.y,
        color,
        dashed,
        emphasized,
        animated,
        cable.bidirectional,
        tick,
    );
    Some((mx, my, color))
}

#[allow(clippy::too_many_arguments)]
fn render_rack_node(
    surface: &mut Surface,
    state: &AppState,
    node: &RackNode,
    hovered: bool,
    selected: bool,
    node_idx: usize,
    pal: &Palette,
    tick: u32,
) {
    let r = node.rect;
    let bg = if hovered {
        pal.card_bg_hover
    } else {
        pal.card_bg
    };
    let border = if selected {
        pal.card_selected
    } else if hovered {
        pal.btn_active_border
    } else {
        pal.card_bezel
    };

    let hud = state.theme.is_tactical_hud();
    let rad_card = if hud { 0 } else { 7 };
    let rad_hdr = if hud { 0 } else { 6 };
    let rad_pill = if hud { 0 } else { 3 };
    surface.fill_round_rect(r.x, r.y, r.w, r.h, rad_card, bg);
    surface.fill_round_rect(r.x + 1, r.y + 1, r.w - 2, 19, rad_hdr, pal.card_header_bg);
    surface.hline(r.x + 2, r.x + r.w - 2, r.y + 20, pal.well_border);
    // 1px hardware bevels (top specular, bottom shadow)
    surface.hline(r.x + 6, r.x + r.w - 6, r.y + 1, pal.card_bevel_top);
    surface.hline(r.x + 6, r.x + r.w - 6, r.y + r.h - 2, pal.card_bevel_bot);
    surface.stroke_round_rect(
        r.x,
        r.y,
        r.w,
        r.h,
        rad_card,
        if selected { 2 } else { 1 },
        border,
    );

    // Rack corner rivets
    surface.fill_rect(r.x + 5, r.y + 5, 2, 2, pal.card_rivet);
    surface.fill_rect(r.x + r.w - 7, r.y + 5, 2, 2, pal.card_rivet);

    // Header title + optional SHA LED pill + transport badge
    let badge_w = measure_text(&node.transport_badge, 1) + 10;
    let badge_x = r.x + r.w - badge_w - 12;
    surface.fill_round_rect(badge_x, r.y + 4, badge_w, 13, rad_pill, pal.oled_bg);
    draw_text_clipped(
        surface,
        badge_x + 5,
        r.y + 7,
        &node.transport_badge,
        pal.signal_cyan,
        1,
        Some(PATCHBAY_VIEWPORT),
    );
    let mut title_max_right = badge_x - 4;
    if matches!(node.kind, NodeKind::McpServer) {
        if let Some(hst) = node.hash_state {
            let pill_w = 40;
            let pill_x = badge_x - pill_w - 6;
            let lit = !matches!(hst, HashMatchState::Unknown);
            let pulse = matches!(hst, HashMatchState::Checking);
            surface.fill_round_rect(pill_x, r.y + 4, pill_w, 13, rad_pill, pal.oled_bg);
            surface.stroke_round_rect(
                pill_x,
                r.y + 4,
                pill_w,
                13,
                rad_pill,
                1,
                if lit {
                    with_alpha(hst.color_in(pal), 140)
                } else {
                    pal.well_border
                },
            );
            surface.draw_led_jewel(
                pill_x + 8,
                r.y + 10,
                3,
                hst.color_in(pal),
                lit,
                pulse,
                pal,
                tick,
            );
            draw_text_clipped(
                surface,
                pill_x + 15,
                r.y + 7,
                "SHA",
                if lit { hst.color_in(pal) } else { pal.text_dim },
                1,
                Some(PATCHBAY_VIEWPORT),
            );
            title_max_right = pill_x - 4;
        } else if node.manual_only {
            let pill_w = 34;
            let pill_x = badge_x - pill_w - 6;
            surface.fill_round_rect(pill_x, r.y + 4, pill_w, 13, rad_pill, pal.oled_bg);
            draw_text_clipped(
                surface,
                pill_x + 5,
                r.y + 7,
                "LAZY",
                pal.sem_amber,
                1,
                Some(PATCHBAY_VIEWPORT),
            );
            title_max_right = pill_x - 4;
        }
    }
    draw_text_elided(
        surface,
        r.x + 12,
        r.y + 7,
        title_max_right - (r.x + 12),
        &node.name,
        pal.text_primary,
        1,
    );

    match node.kind {
        NodeKind::HostBus => render_host_body(surface, state, node, pal, tick),
        NodeKind::McpServer => {
            render_server_body(surface, node, state.hovered_hit, node_idx, hud, pal, tick)
        }
        NodeKind::OracleBank => render_oracle_bank_body(surface, node, pal, tick),
        NodeKind::RustBridge | NodeKind::GhydraBridge | NodeKind::UpstreamBank => {
            render_bridge_body(surface, node, pal, tick)
        }
    }

    for j in &node.in_jacks {
        surface.draw_jack(j.x, j.y, j.state, true, pal);
    }
    for j in &node.out_jacks {
        surface.draw_jack(j.x, j.y, j.state, false, pal);
    }
}

fn render_host_body(
    surface: &mut Surface,
    state: &AppState,
    node: &RackNode,
    pal: &Palette,
    tick: u32,
) {
    let r = node.rect;
    surface.draw_semaphore(r.x + 12, r.y + 28, node.state, pal, tick);
    draw_text(
        surface,
        r.x + 36,
        r.y + 30,
        node.state.label(),
        node.state.color_in(pal),
        2,
    );
    draw_text_elided(
        surface,
        r.x + 36,
        r.y + 50,
        r.w - 48,
        &node.subtitle,
        pal.text_dim,
        1,
    );

    surface.hline(r.x + 12, r.x + r.w - 14, r.y + 74, pal.well_border);

    draw_text(surface, r.x + 12, r.y + 82, "BUS STATUS", pal.text_dim, 1);
    draw_text_elided(
        surface,
        r.x + 12,
        r.y + 95,
        r.w - 28,
        &node.target_display,
        pal.text_secondary,
        1,
    );

    let rtt_str = match node.rtt_ms {
        Some(ms) => format!("AVG RTT: {} ms", ms),
        None => String::from("AVG RTT: -- ms"),
    };
    draw_text(
        surface,
        r.x + 12,
        r.y + 112,
        &rtt_str,
        pal.text_secondary,
        1,
    );
    let vu_lit = match node.rtt_ms {
        Some(ms) => ((ms / 40).min(14) as usize).max(1),
        None => 0,
    };
    draw_text(surface, r.x + 12, r.y + 126, "TX", pal.text_dim, 1);
    surface.draw_vu_meter(r.x + 30, r.y + 126, 14, vu_lit, pal);
    draw_text(surface, r.x + 12, r.y + 138, "RX", pal.text_dim, 1);
    surface.draw_vu_meter(
        r.x + 30,
        r.y + 138,
        14,
        if matches!(node.state, SemaphoreState::Ok) {
            9
        } else {
            vu_lit
        },
        pal,
    );

    // RTT Oscilloscope Sparkline
    surface.draw_sparkline(
        r.x + 12,
        r.y + 154,
        r.w - 26,
        42,
        &state.host_rtt_history,
        pal.signal_cyan,
        with_alpha(pal.signal_cyan, 48),
        pal.oled_bg,
        pal.well_border,
    );
    draw_text(surface, r.x + 17, r.y + 159, "RTT WAVE", pal.text_dim, 1);

    let spec_line = format!(
        "SPEC {}  DBG:{}",
        node.protocol_version, state.active_debug_sessions
    );
    draw_text_elided(
        surface,
        r.x + 12,
        r.y + 205,
        r.w - 24,
        &spec_line,
        pal.text_oled,
        1,
    );

    // Recessed Binary SHA-256 Hash Match LED Panel
    let hbox = Rect::new(r.x + 12, r.y + 224, r.w - 26, 68);
    let hbox_r = if state.theme.is_tactical_hud() { 0 } else { 6 };
    let hst = node.hash_state.unwrap_or(HashMatchState::Unknown);
    let lit = !matches!(hst, HashMatchState::Unknown);
    let pulse = matches!(hst, HashMatchState::Checking);
    surface.fill_round_rect(hbox.x, hbox.y, hbox.w, hbox.h, hbox_r, pal.oled_bg);
    surface.stroke_round_rect(
        hbox.x,
        hbox.y,
        hbox.w,
        hbox.h,
        hbox_r,
        1,
        if lit {
            with_alpha(hst.color_in(pal), 135)
        } else {
            pal.well_border
        },
    );
    draw_text(
        surface,
        hbox.x + 10,
        hbox.y + 8,
        "BINARY SHA-256 LED",
        pal.text_dim,
        1,
    );
    surface.draw_led_jewel(
        hbox.x + 22,
        hbox.y + 39,
        7,
        hst.color_in(pal),
        lit,
        pulse,
        pal,
        tick,
    );
    let h_title = match hst {
        HashMatchState::Matched => "HASH MATCH",
        HashMatchState::Mismatch => "HASH MISMATCH",
        HashMatchState::Partial => "HASH PARTIAL",
        HashMatchState::Checking => "CHECKING...",
        HashMatchState::Unknown => "UNVERIFIED",
    };
    draw_text(
        surface,
        hbox.x + 40,
        hbox.y + 29,
        h_title,
        hst.color_in(pal),
        1,
    );
    draw_text_elided(
        surface,
        hbox.x + 40,
        hbox.y + 44,
        hbox.w - 48,
        &node.hash_summary,
        pal.text_secondary,
        1,
    );

    // Parity smoke LED strip
    let p_lit = !matches!(state.parity_state, ParityState::Unknown);
    let p_pulse = matches!(state.parity_state, ParityState::Running);
    surface.draw_led_jewel(
        r.x + 20,
        r.y + 314,
        4,
        state.parity_state.color_in(pal),
        p_lit,
        p_pulse,
        pal,
        tick,
    );
    let p_str = if state.parity_results.is_empty() {
        String::from("PARITY SMOKE: [SMK]")
    } else {
        let ok_n = state.parity_results.iter().filter(|x| x.ok).count();
        format!("PARITY: {}/{} OK", ok_n, state.parity_results.len())
    };
    draw_text_elided(
        surface,
        r.x + 32,
        r.y + 311,
        r.w - 46,
        &p_str,
        state.parity_state.color_in(pal),
        1,
    );

    draw_text(
        surface,
        r.x + 12,
        r.y + 344,
        "OUT JACKS ->",
        pal.text_dim,
        1,
    );
}

fn render_server_body(
    surface: &mut Surface,
    node: &RackNode,
    hovered_hit: Option<HitTarget>,
    node_idx: usize,
    sharp: bool,
    pal: &Palette,
    tick: u32,
) {
    let r = node.rect;
    surface.draw_semaphore(r.x + 12, r.y + 26, node.state, pal, tick);

    let bx = r.x + 36;
    let max_text_w = r.w - 50;

    let status_line = match node.state {
        SemaphoreState::Ok => {
            let ms = node.rtt_ms.unwrap_or(0);
            format!("OK  {}ms  {} tools", ms, node.tool_count)
        }
        SemaphoreState::Degraded => {
            let ms = node.rtt_ms.unwrap_or(0);
            format!("WARN {}ms  {} tools", ms, node.tool_count)
        }
        SemaphoreState::Probing => String::from("PROBING HANDSHAKE..."),
        SemaphoreState::Error => {
            if node.last_error.is_empty() {
                String::from("ERROR: CONNECTION FAILED")
            } else {
                format!("ERR: {}", node.last_error)
            }
        }
        SemaphoreState::Disabled => String::from("DISABLED IN CONFIG"),
        SemaphoreState::Idle => {
            if node.manual_only {
                String::from("LAZY (CLICK PING TO PROBE)")
            } else {
                String::from("STANDBY (NOT PROBED)")
            }
        }
    };
    draw_text_elided(
        surface,
        bx,
        r.y + 26,
        max_text_w,
        &status_line,
        node.state.color_in(pal),
        1,
    );
    draw_text_elided(
        surface,
        bx,
        r.y + 39,
        max_text_w,
        &node.target_display,
        pal.text_dim,
        1,
    );

    let segs = 10usize;
    let lit = match node.state {
        SemaphoreState::Ok | SemaphoreState::Degraded => {
            let ms = node.rtt_ms.unwrap_or(10);
            ((ms / 50) as usize + 2).min(segs)
        }
        SemaphoreState::Probing => ((tick as usize / 3) % segs) + 1,
        _ => 0,
    };
    surface.draw_vu_meter(bx, r.y + 56, segs, lit, pal);

    if !node.protocol_version.is_empty() {
        draw_text_elided(
            surface,
            bx + 76,
            r.y + 56,
            r.w - 134,
            &node.protocol_version,
            pal.text_dim,
            1,
        );
    }

    if let Some(btn) = node.probe_btn {
        let is_hov = hovered_hit == Some(HitTarget::NodeProbe(node_idx));
        draw_button(surface, btn, "PING", is_hov, false, sharp, pal);
    }
}

fn render_oracle_bank_body(surface: &mut Surface, node: &RackNode, pal: &Palette, tick: u32) {
    let r = node.rect;
    surface.draw_semaphore(r.x + 12, r.y + 26, node.state, pal, tick);

    // Dedicated SHA-256 jewel LED badge
    let hst = node.hash_state.unwrap_or(HashMatchState::Unknown);
    let h_lit = !matches!(hst, HashMatchState::Unknown);
    let h_pulse = matches!(hst, HashMatchState::Checking);
    let badge = Rect::new(r.x + r.w - 60, r.y + 26, 48, 22);
    surface.fill_round_rect(badge.x, badge.y, badge.w, badge.h, 5, pal.oled_bg);
    surface.stroke_round_rect(
        badge.x,
        badge.y,
        badge.w,
        badge.h,
        5,
        1,
        if h_lit {
            with_alpha(hst.color_in(pal), 145)
        } else {
            pal.well_border
        },
    );
    surface.draw_led_jewel(
        badge.x + 11,
        badge.y + 11,
        4,
        hst.color_in(pal),
        h_lit,
        h_pulse,
        pal,
        tick,
    );
    draw_text(
        surface,
        badge.x + 21,
        badge.y + 8,
        "SHA",
        if h_lit {
            hst.color_in(pal)
        } else {
            pal.text_dim
        },
        1,
    );

    draw_text_elided(
        surface,
        r.x + 36,
        r.y + 28,
        r.w - 102,
        &node.subtitle,
        node.state.color_in(pal),
        1,
    );
    if !node.protocol_version.is_empty() {
        draw_text_elided(
            surface,
            r.x + 36,
            r.y + 42,
            r.w - 102,
            &node.protocol_version,
            pal.text_dim,
            1,
        );
    }

    draw_text(surface, r.x + 15, r.y + 66, "B", pal.text_dim, 1);
    draw_text(surface, r.x + 28, r.y + 66, "H", pal.text_dim, 1);
    draw_text(surface, r.x + 41, r.y + 66, "ORACLE", pal.text_dim, 1);
    draw_text(surface, r.x + 82, r.y + 66, "VER / HASH", pal.text_dim, 1);

    let mut ry = r.y + 77;
    for (name, bin_st, row_hst, desc) in node.detail_rows.iter().take(5) {
        surface.fill_circle(r.x + 17, ry + 3, 3, bin_st.color_in(pal));
        let row_lit = !matches!(row_hst, HashMatchState::Unknown);
        let row_pulse = matches!(row_hst, HashMatchState::Checking);
        surface.draw_led_jewel(
            r.x + 30,
            ry + 3,
            3,
            row_hst.color_in(pal),
            row_lit,
            row_pulse,
            pal,
            tick,
        );
        draw_text(surface, r.x + 41, ry, name, pal.text_primary, 1);
        draw_text_elided(surface, r.x + 82, ry, r.w - 94, desc, pal.text_secondary, 1);
        ry += 15;
    }
}

fn render_bridge_body(surface: &mut Surface, node: &RackNode, pal: &Palette, tick: u32) {
    let r = node.rect;
    surface.draw_semaphore(r.x + 12, r.y + 24, node.state, pal, tick);
    draw_text_elided(
        surface,
        r.x + 36,
        r.y + 26,
        r.w - 48,
        &node.subtitle,
        node.state.color_in(pal),
        1,
    );
    draw_text_elided(
        surface,
        r.x + 36,
        r.y + 40,
        r.w - 48,
        &node.target_display,
        pal.text_secondary,
        1,
    );
    if !node.protocol_version.is_empty() && r.h >= 72 {
        draw_text_elided(
            surface,
            r.x + 36,
            r.y + 54,
            r.w - 48,
            &node.protocol_version,
            pal.text_dim,
            1,
        );
    }
}

fn render_inspector(surface: &mut Surface, state: &AppState, pal: &Palette) {
    let hud = state.theme.is_tactical_hud();
    let r = Rect::new(12, 474, 936, 94);
    let rad = if hud { 0 } else { 8 };
    surface.fill_round_rect(r.x, r.y, r.w, r.h, rad, pal.oled_bg);
    surface.stroke_round_rect(r.x, r.y, r.w, r.h, rad, 1, pal.oled_border);

    let focus = state.selected_node.or(state.hovered_node).unwrap_or(0);
    if let Some(node) = state.nodes.get(focus) {
        let head = format!(
            "[{}] {}  //  {}  //  {}",
            node.state.label(),
            node.name,
            node.transport_badge,
            node.subtitle
        );
        draw_text_elided(surface, r.x + 14, r.y + 12, 718, &head, pal.text_oled, 1);

        if state.inspector_tools_mode && !node.all_tools.is_empty() {
            let filtered = state.filtered_tools(node);
            let per_page = 6usize;
            let total_pages = filtered.len().div_ceil(per_page);
            let page = state.inspector_tool_page.min(total_pages.saturating_sub(1));
            let start = page * per_page;
            let end = (start + per_page).min(filtered.len());
            let slice = &filtered[start..end];
            let l2 = if state.tool_filter.is_empty() {
                format!(
                    "TOOLS ({}/{} p.{}/{}): {} [TYPE TO FILTER]",
                    filtered.len(),
                    node.tool_count,
                    page + 1,
                    total_pages.max(1),
                    slice.join(", ")
                )
            } else {
                format!(
                    "TOOLS [{}] ({}/{} p.{}/{}): {}",
                    state.tool_filter,
                    filtered.len(),
                    node.tool_count,
                    page + 1,
                    total_pages.max(1),
                    if slice.is_empty() {
                        String::from("<no match — Esc clears>")
                    } else {
                        slice.join(", ")
                    }
                )
            };
            draw_text_elided(
                surface,
                r.x + 14,
                r.y + 30,
                r.w - 28,
                &l2,
                pal.text_primary,
                1,
            );
        } else {
            let line2 = if !node.last_error.is_empty() {
                format!("DIAGNOSTIC: {}", node.last_error)
            } else if !node.tool_preview.is_empty() {
                format!(
                    "TARGET: {}  |  TOOLS ({}): {}",
                    node.target_display,
                    node.tool_count,
                    node.tool_preview.join(", ")
                )
            } else {
                format!(
                    "TARGET: {}  |  PROTOCOL: {}",
                    node.target_display,
                    if node.protocol_version.is_empty() {
                        "n/a"
                    } else {
                        &node.protocol_version
                    }
                )
            };
            draw_text_elided(
                surface,
                r.x + 14,
                r.y + 30,
                r.w - 28,
                &line2,
                if node.last_error.is_empty() {
                    pal.text_primary
                } else {
                    pal.sem_red
                },
                1,
            );
        }

        let line3 = if !state.hash_diff_line.is_empty()
            && matches!(node.kind, NodeKind::HostBus | NodeKind::OracleBank)
        {
            format!("HASH ALERT: {}", state.hash_diff_line)
        } else if !state.parity_results.is_empty() && matches!(node.kind, NodeKind::HostBus) {
            let parts: Vec<String> = state
                .parity_results
                .iter()
                .map(|p| {
                    format!(
                        "{}:{}({}ms)",
                        p.runtime,
                        if p.ok { "OK" } else { "ERR" },
                        p.rtt_ms
                    )
                })
                .collect();
            format!("PARITY SMOKE: {}", parts.join(" | "))
        } else if !state.hub_hashes.is_empty()
            && (matches!(node.kind, NodeKind::HostBus) || node.name == "ahk-mcp")
        {
            let parts: Vec<String> = state
                .hub_hashes
                .iter()
                .map(|h| {
                    if h.missing {
                        format!("{}:MISS", h.name)
                    } else {
                        let short = h.sha256.get(..8).unwrap_or(&h.sha256);
                        format!("{}:{}..", h.name, short)
                    }
                })
                .collect();
            format!("HUB BINARIES: {}", parts.join(" | "))
        } else {
            match node.kind {
                NodeKind::OracleBank => {
                    let mut parts = Vec::new();
                    for (n, _, hst, d) in &node.detail_rows {
                        parts.push(format!("{n}:{}({d})", hst.label()));
                    }
                    if parts.is_empty() {
                        String::from("ORACLES: run PROBE to query live ahk-mcp version telemetry")
                    } else {
                        format!("ORACLES: {}", parts.join(" | "))
                    }
                }
                NodeKind::McpServer => {
                    let rtt = node
                        .rtt_ms
                        .map(|m| format!("{m} ms"))
                        .unwrap_or_else(|| String::from("--"));
                    let stats = if node.probe_total_count > 0 {
                        let minmax = match (node.rtt_min_ms, node.rtt_max_ms) {
                            (Some(mn), Some(mx)) => format!("  MIN:{mn}ms  MAX:{mx}ms"),
                            _ => String::new(),
                        };
                        format!(
                            "  |  UP:{}/{}{}",
                            node.probe_ok_count, node.probe_total_count, minmax
                        )
                    } else {
                        String::new()
                    };
                    if let Some(hst) = node.hash_state {
                        format!(
                            "RTT: {}{}  |  BIN HASH: [{}] {}",
                            rtt,
                            stats,
                            hst.label(),
                            node.hash_summary
                        )
                    } else {
                        format!("RTT: {}{}  |  RIGHT-CLICK MENU", rtt, stats)
                    }
                }
                _ => format!(
                    "BIN HASH LED: [{}] {}",
                    node.hash_state.unwrap_or(HashMatchState::Unknown).label(),
                    node.hash_summary
                ),
            }
        };
        let l3_col = if !state.hash_diff_line.is_empty()
            && matches!(node.kind, NodeKind::HostBus | NodeKind::OracleBank)
        {
            pal.sem_red
        } else {
            pal.text_secondary
        };
        draw_text_elided(surface, r.x + 14, r.y + 48, r.w - 28, &line3, l3_col, 1);
    }

    // Inspector quick-action buttons
    let hud = state.theme.is_tactical_hud();
    draw_button(
        surface,
        BTN_TOOLS_RECT,
        "TOOLS",
        matches!(state.hovered_hit, Some(HitTarget::ToolsToggleBtn)),
        state.inspector_tools_mode,
        hud,
        pal,
    );
    if state.inspector_tools_mode {
        draw_button(
            surface,
            BTN_TOOLS_PREV_RECT,
            "<",
            matches!(state.hovered_hit, Some(HitTarget::ToolsPrevBtn)),
            false,
            hud,
            pal,
        );
        draw_button(
            surface,
            BTN_TOOLS_NEXT_RECT,
            ">",
            matches!(state.hovered_hit, Some(HitTarget::ToolsNextBtn)),
            false,
            hud,
            pal,
        );
    }
    draw_button(
        surface,
        BTN_COPY_RECT,
        "COPY",
        matches!(state.hovered_hit, Some(HitTarget::CopyBtn)),
        false,
        hud,
        pal,
    );
    draw_button(
        surface,
        BTN_OPEN_RECT,
        "OPEN",
        matches!(state.hovered_hit, Some(HitTarget::OpenBtn)),
        false,
        hud,
        pal,
    );

    let zoom_pct = state.zoom_percent;
    let alpha_pct = (state.chassis_alpha as u32 * 100 + 127) / 255;
    let live_tag = match &state.live_hub {
        Some(h) if h.ui_port > 0 && h.dap_port > 0 => {
            format!("[U] UI:{} DAP:{}  ", h.ui_port, h.dap_port)
        }
        Some(h) if h.ui_port > 0 => format!("[U] UI:{}  ", h.ui_port),
        Some(h) if h.dap_port > 0 => format!("DAP:{}  ", h.dap_port),
        _ => String::new(),
    };
    let legend = format!(
        "{live_tag}[R] PROBE  [S] SMOKE  [F] FILTER  [T] THEME  [M] MINI  [P] PIN  [CTRL+/-] ZOOM({zoom_pct}%)  [ALT+WHL] ALPHA({alpha_pct}%)"
    );
    draw_text_elided(
        surface,
        r.x + 14,
        r.y + 72,
        r.w - 28,
        &legend,
        pal.text_dim,
        1,
    );
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::{LoadedConfig, parse_mcp_config_json};
    use crate::mcp::{AhkMcpTelemetry, OracleInfo};
    use crate::model::{FilterMode, ProbeUpdate};

    #[test]
    fn renders_full_and_mini_frames_across_themes() {
        let cfg_raw = r#"{
            "mcpServers": {
                "ahk-mcp": { "command": "ahk-mcp.exe", "args": [] },
                "ahk-rust": { "command": "ahk.exe", "args": ["--mcp"], "env": { "AHK_REFERENCE_MCP": "ahk-mcp.exe" } },
                "ahk-headless": { "command": "ahk-headless.exe", "args": ["--mcp"] }
            }
        }"#;
        let servers = parse_mcp_config_json(cfg_raw, "mcp_config.json");
        let mut state = AppState::new(
            LoadedConfig {
                servers,
                config_label: String::from("mcp_config.json"),
                ..Default::default()
            },
            FilterMode::Ahk,
        );
        state.apply_update(ProbeUpdate {
            server_name: String::from("ahk-mcp"),
            state: SemaphoreState::Ok,
            rtt_ms: Some(24),
            protocol_version: String::from("2025-03-26"),
            server_name_info: String::from("ahk-mcp"),
            server_version_info: String::from("2.0.0"),
            tool_count: 8,
            tool_preview: alloc::vec![
                String::from("version"),
                String::from("check"),
                String::from("run")
            ],
            all_tools: alloc::vec![
                String::from("version"),
                String::from("check"),
                String::from("run")
            ],
            error: String::new(),
            telemetry: Some(AhkMcpTelemetry {
                tool_profile: String::from("compact"),
                oracles: alloc::vec![OracleInfo {
                    name: String::from("v2"),
                    version: String::from("2.0.33"),
                    bits: 64,
                    checksum_matched: true,
                    is_latest_checksum: true,
                    hash_overridden: false,
                    sha256: String::from(
                        "b16d6e9ae90ac154a0940139cfeb0874ebab7eec4e4972fb181be42282ab57e9"
                    ),
                    expected_sha256: String::from(
                        "b16d6e9ae90ac154a0940139cfeb0874ebab7eec4e4972fb181be42282ab57e9"
                    ),
                    path: String::from("C:\\ahk\\AutoHotkey64.exe"),
                }],
                rust_ahk_configured: true,
                rust_ahk_connected: true,
                rust_ahk_mode: String::from("stdio"),
                rust_ahk_path: String::from("C:\\ahk\\ahk.exe"),
                rust_ahk_sha256_pinned: true,
                active_debug_sessions: 0,
                ghydra_connected: false,
                ghydra_url: String::new(),
                ghydra_program: String::new(),
                upstreams: alloc::vec![],
            }),
        });

        for &theme in crate::theme::ThemeId::ALL {
            state.theme = theme;
            let (fw, fh) = state.canvas_model_size();
            let mut full_surf = Surface::new(fw as u32, fh as u32, 100);
            render_frame(&mut full_surf, &state, 15);
            let bmp = full_surf.encode_bmp_24(0x00101216);
            assert_eq!(&bmp[0..2], b"BM");
        }

        state.toggle_compact();
        state.cycle_theme();
        let (mw, mh) = state.canvas_model_size();
        let mut mini_surf = Surface::new(mw as u32, mh as u32, 100);
        render_frame(&mut mini_surf, &state, 15);
        assert_eq!(mini_surf.pixels.len(), (mw * mh) as usize);
    }
}
