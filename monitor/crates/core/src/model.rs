// SPDX-License-Identifier: AGPL-3.0-only

//! VST patchbay graph model, deterministic 3-column rack layout, and live state.

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::config::{
    LoadedConfig, ServerSpec, TransportSpec, sanitize_display_target, short_basename,
};
use crate::hit::HitTarget;
use crate::mcp::AhkMcpTelemetry;
use crate::placement::{Anchor, PersistedSettings};
use crate::theme::{
    self, CHASSIS_ALPHA, MINI_HEIGHT, MINI_WIDTH, MODEL_HEIGHT, MODEL_WIDTH, Palette, SHADOW_PAD,
    ThemeId,
};

pub const MIN_ZOOM_PERCENT: u32 = 50;
pub const MAX_ZOOM_PERCENT: u32 = 220;
pub const ZOOM_STEPS: [u32; 10] = [50, 65, 80, 90, 100, 115, 130, 150, 180, 220];
pub const AUTO_INTERVALS: [u64; 4] = [0, 15, 30, 60];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SemaphoreState {
    Idle,
    Probing,
    Ok,
    Degraded,
    Error,
    Disabled,
}

impl SemaphoreState {
    pub fn label(self) -> &'static str {
        match self {
            SemaphoreState::Idle => "IDLE",
            SemaphoreState::Probing => "PROBING",
            SemaphoreState::Ok => "OK",
            SemaphoreState::Degraded => "WARN",
            SemaphoreState::Error => "ERR",
            SemaphoreState::Disabled => "OFF",
        }
    }

    pub fn color(self) -> u32 {
        self.color_in(&theme::PALETTE_OBSIDIAN)
    }

    pub fn color_in(self, pal: &Palette) -> u32 {
        match self {
            SemaphoreState::Idle => pal.signal_cyan,
            SemaphoreState::Probing | SemaphoreState::Degraded => pal.sem_amber,
            SemaphoreState::Ok => pal.sem_green,
            SemaphoreState::Error => pal.sem_red,
            SemaphoreState::Disabled => pal.sem_off,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HashMatchState {
    Unknown,
    Checking,
    Matched,
    Partial,
    Mismatch,
}

impl HashMatchState {
    pub fn label(self) -> &'static str {
        match self {
            HashMatchState::Unknown => "--",
            HashMatchState::Checking => "CHECK",
            HashMatchState::Matched => "MATCH",
            HashMatchState::Partial => "PART",
            HashMatchState::Mismatch => "FAIL",
        }
    }

    pub fn color(self) -> u32 {
        self.color_in(&theme::PALETTE_OBSIDIAN)
    }

    pub fn color_in(self, pal: &Palette) -> u32 {
        match self {
            HashMatchState::Unknown => pal.sem_off,
            HashMatchState::Checking | HashMatchState::Partial => pal.sem_amber,
            HashMatchState::Matched => pal.sem_green,
            HashMatchState::Mismatch => pal.sem_red,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ParityState {
    Unknown,
    Running,
    Ok,
    Partial,
    Diff,
}

impl ParityState {
    pub fn label(self) -> &'static str {
        match self {
            ParityState::Unknown => "--",
            ParityState::Running => "RUN",
            ParityState::Ok => "OK",
            ParityState::Partial => "PART",
            ParityState::Diff => "DIFF",
        }
    }

    pub fn color_in(self, pal: &Palette) -> u32 {
        match self {
            ParityState::Unknown => pal.sem_off,
            ParityState::Running | ParityState::Partial => pal.sem_amber,
            ParityState::Ok => pal.sem_green,
            ParityState::Diff => pal.sem_red,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LocalHashCheck {
    pub name: String,
    pub matched: bool,
    pub missing: bool,
    pub actual_sha256: String,
    pub expected_sha256: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HubBinaryHash {
    pub name: String,
    pub sha256: String,
    pub missing: bool,
    pub pinned_ok: Option<bool>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ParityResult {
    pub runtime: String,
    pub ok: bool,
    pub rtt_ms: u32,
    pub detail: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LiveHubInfo {
    pub pid: u32,
    pub ui_url: String,
    pub ui_port: u16,
    pub dap_port: u16,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NodeKind {
    HostBus,
    McpServer,
    OracleBank,
    RustBridge,
    GhydraBridge,
    UpstreamBank,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CableKind {
    JsonRpc,
    PeerBridge,
    OracleExec,
    RestBridge,
    Upstream,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FilterMode {
    Ahk,
    All,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct Rect {
    pub x: i32,
    pub y: i32,
    pub w: i32,
    pub h: i32,
}

impl Rect {
    #[inline]
    pub const fn new(x: i32, y: i32, w: i32, h: i32) -> Self {
        Self { x, y, w, h }
    }

    #[inline]
    pub fn contains(self, px: i32, py: i32) -> bool {
        px >= self.x && px < self.x + self.w && py >= self.y && py < self.y + self.h
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Jack {
    pub x: i32,
    pub y: i32,
    pub is_input: bool,
    pub state: SemaphoreState,
}

#[derive(Debug, Clone)]
pub struct RackNode {
    pub id: String,
    pub name: String,
    pub subtitle: String,
    pub kind: NodeKind,
    pub transport_badge: String,
    pub state: SemaphoreState,
    pub rtt_ms: Option<u32>,
    pub protocol_version: String,
    pub tool_count: usize,
    pub tool_preview: Vec<String>,
    pub all_tools: Vec<String>,
    pub target_display: String,
    pub last_error: String,
    pub hash_state: Option<HashMatchState>,
    pub hash_summary: String,
    pub detail_rows: Vec<(String, SemaphoreState, HashMatchState, String)>,
    pub rect: Rect,
    pub probe_btn: Option<Rect>,
    pub in_jacks: Vec<Jack>,
    pub out_jacks: Vec<Jack>,
    pub server_idx: Option<usize>,
    pub manual_only: bool,
    pub probe_ok_count: u32,
    pub probe_total_count: u32,
    pub rtt_min_ms: Option<u32>,
    pub rtt_max_ms: Option<u32>,
}

#[derive(Debug, Clone)]
pub struct PatchCable {
    pub src_node: usize,
    pub src_jack: usize,
    pub dst_node: usize,
    pub dst_jack: usize,
    pub kind: CableKind,
    pub state: SemaphoreState,
    pub bidirectional: bool,
    pub label: String,
}

#[derive(Debug, Clone)]
pub struct ServerRuntime {
    pub state: SemaphoreState,
    pub rtt_ms: Option<u32>,
    pub rtt_history: Vec<u32>,
    pub protocol_version: String,
    pub server_name: String,
    pub server_version: String,
    pub tool_count: usize,
    pub tool_preview: Vec<String>,
    pub all_tools: Vec<String>,
    pub last_error: String,
    pub telemetry: Option<AhkMcpTelemetry>,
    pub manual_only: bool,
    pub probe_ok_count: u32,
    pub probe_total_count: u32,
    pub rtt_min_ms: Option<u32>,
    pub rtt_max_ms: Option<u32>,
}

fn default_manual_only(spec: &ServerSpec) -> bool {
    if spec.is_ahk_ecosystem {
        return false;
    }
    match &spec.transport {
        TransportSpec::Stdio { command, .. } => {
            let low = command.to_ascii_lowercase();
            low == "npx" || low.ends_with("npx.cmd") || low == "uvx" || low.ends_with("uvx.exe")
        }
        _ => false,
    }
}

impl ServerRuntime {
    pub fn from_spec(spec: &ServerSpec) -> Self {
        Self {
            state: if spec.disabled {
                SemaphoreState::Disabled
            } else {
                SemaphoreState::Idle
            },
            rtt_ms: None,
            rtt_history: Vec::new(),
            protocol_version: String::new(),
            server_name: String::new(),
            server_version: String::new(),
            tool_count: 0,
            tool_preview: Vec::new(),
            all_tools: Vec::new(),
            last_error: String::new(),
            telemetry: None,
            manual_only: default_manual_only(spec),
            probe_ok_count: 0,
            probe_total_count: 0,
            rtt_min_ms: None,
            rtt_max_ms: None,
        }
    }
}

/// Update message sent from a probe worker thread to the UI/CLI loop.
#[derive(Debug, Clone)]
pub struct ProbeUpdate {
    pub server_name: String,
    pub state: SemaphoreState,
    pub rtt_ms: Option<u32>,
    pub protocol_version: String,
    pub server_name_info: String,
    pub server_version_info: String,
    pub tool_count: usize,
    pub tool_preview: Vec<String>,
    pub all_tools: Vec<String>,
    pub error: String,
    pub telemetry: Option<AhkMcpTelemetry>,
}

pub const PATCHBAY_VIEWPORT: Rect = Rect::new(14, 72, 932, 390);
pub const SERVER_CARD_W: i32 = 312;
pub const SERVER_CARD_H: i32 = 74;
pub const SERVER_CARD_GAP: i32 = 10;

pub struct AppState {
    pub config: LoadedConfig,
    pub runtimes: Vec<ServerRuntime>,
    pub filter: FilterMode,
    pub scroll_y: i32,
    pub max_scroll_y: i32,
    pub selected_node: Option<usize>,
    pub hovered_node: Option<usize>,
    pub hovered_hit: Option<HitTarget>,
    pub hover_pos: Option<(i32, i32)>,
    pub pinned: bool,
    pub probing_active: bool,
    pub theme: ThemeId,
    pub compact_mode: bool,
    pub zoom_percent: u32,
    pub chassis_alpha: u8,
    pub auto_interval_secs: u64,
    pub nodes: Vec<RackNode>,
    pub cables: Vec<PatchCable>,
    pub count_ok: usize,
    pub count_warn: usize,
    pub count_err: usize,
    pub count_off: usize,
    pub host_rtt_history: Vec<u32>,
    pub local_hashes: Vec<LocalHashCheck>,
    pub hub_hashes: Vec<HubBinaryHash>,
    pub hash_state: HashMatchState,
    pub hash_matched: usize,
    pub hash_mismatched: usize,
    pub hash_total: usize,
    pub hash_diff_line: String,
    pub parity_state: ParityState,
    pub parity_results: Vec<ParityResult>,
    pub active_debug_sessions: usize,
    pub live_hub: Option<LiveHubInfo>,
    pub inspector_tools_mode: bool,
    pub inspector_tool_page: usize,
    pub tool_filter: String,
    pub toast_text: String,
    pub toast_ticks: u32,
    pub alert_flash_ticks: u8,
    pub placements: Vec<(String, Anchor)>,
}

impl AppState {
    pub fn new(config: LoadedConfig, filter: FilterMode) -> Self {
        let runtimes = config
            .servers
            .iter()
            .map(ServerRuntime::from_spec)
            .collect();
        let mut s = Self {
            config,
            runtimes,
            filter,
            scroll_y: 0,
            max_scroll_y: 0,
            selected_node: None,
            hovered_node: None,
            hovered_hit: None,
            hover_pos: None,
            pinned: true,
            probing_active: false,
            theme: ThemeId::Obsidian,
            compact_mode: false,
            zoom_percent: 100,
            chassis_alpha: CHASSIS_ALPHA,
            auto_interval_secs: 0,
            nodes: Vec::new(),
            cables: Vec::new(),
            count_ok: 0,
            count_warn: 0,
            count_err: 0,
            count_off: 0,
            host_rtt_history: Vec::new(),
            local_hashes: Vec::new(),
            hub_hashes: Vec::new(),
            hash_state: HashMatchState::Unknown,
            hash_matched: 0,
            hash_mismatched: 0,
            hash_total: 0,
            hash_diff_line: String::new(),
            parity_state: ParityState::Unknown,
            parity_results: Vec::new(),
            active_debug_sessions: 0,
            live_hub: None,
            inspector_tools_mode: false,
            inspector_tool_page: 0,
            tool_filter: String::new(),
            toast_text: String::new(),
            toast_ticks: 0,
            alert_flash_ticks: 0,
            placements: Vec::new(),
        };
        s.rebuild_layout();
        s
    }

    pub fn apply_persisted(&mut self, p: &PersistedSettings) {
        self.theme = p.theme;
        self.compact_mode = p.compact;
        self.pinned = p.pinned;
        self.filter = if p.filter_all {
            FilterMode::All
        } else {
            FilterMode::Ahk
        };
        self.zoom_percent = p.zoom_percent.clamp(MIN_ZOOM_PERCENT, MAX_ZOOM_PERCENT);
        self.chassis_alpha = p.opacity.clamp(150, 255);
        self.auto_interval_secs = p.auto_interval_secs;
        self.placements = p.placements.clone();
        for (name, lazy) in &p.lazy_overrides {
            for (idx, srv) in self.config.servers.iter().enumerate() {
                if &srv.name == name {
                    self.runtimes[idx].manual_only = *lazy;
                }
            }
        }
        self.rebuild_layout();
    }

    pub fn to_persisted(&self) -> PersistedSettings {
        let mut lazy_overrides = Vec::new();
        for (idx, srv) in self.config.servers.iter().enumerate() {
            let def = default_manual_only(srv);
            if self.runtimes[idx].manual_only != def {
                lazy_overrides.push((srv.name.clone(), self.runtimes[idx].manual_only));
            }
        }
        PersistedSettings {
            theme: self.theme,
            compact: self.compact_mode,
            pinned: self.pinned,
            filter_all: matches!(self.filter, FilterMode::All),
            zoom_percent: self.zoom_percent,
            opacity: self.chassis_alpha,
            auto_interval_secs: self.auto_interval_secs,
            placements: self.placements.clone(),
            lazy_overrides,
        }
    }

    pub fn canvas_model_size(&self) -> (i32, i32) {
        if self.compact_mode {
            (MINI_WIDTH + SHADOW_PAD * 2, MINI_HEIGHT + SHADOW_PAD * 2)
        } else {
            (MODEL_WIDTH + SHADOW_PAD * 2, MODEL_HEIGHT + SHADOW_PAD * 2)
        }
    }

    pub fn show_toast(&mut self, text: impl Into<String>) {
        self.toast_text = text.into();
        self.toast_ticks = 90;
    }

    pub fn tick_toast(&mut self) -> bool {
        let mut dirty = false;
        if self.toast_ticks > 0 {
            self.toast_ticks -= 1;
            if self.toast_ticks == 0 {
                self.toast_text.clear();
                dirty = true;
            }
        }
        if self.alert_flash_ticks > 0 {
            self.alert_flash_ticks -= 1;
            dirty = true;
        }
        dirty
    }

    pub fn filtered_tools<'a>(&self, node: &'a RackNode) -> Vec<&'a str> {
        if self.tool_filter.is_empty() {
            return node.all_tools.iter().map(String::as_str).collect();
        }
        let needle = self.tool_filter.to_ascii_lowercase();
        node.all_tools
            .iter()
            .filter(|t| t.to_ascii_lowercase().contains(&needle))
            .map(String::as_str)
            .collect()
    }

    pub fn cycle_theme(&mut self) {
        self.theme = self.theme.next();
        self.show_toast(format!(
            "THEME: {}",
            self.theme.display_name().to_ascii_uppercase()
        ));
    }

    pub fn cycle_theme_prev(&mut self) {
        self.theme = self.theme.prev();
        self.show_toast(format!(
            "THEME: {}",
            self.theme.display_name().to_ascii_uppercase()
        ));
    }

    pub fn toggle_compact(&mut self) {
        self.compact_mode = !self.compact_mode;
    }

    pub fn set_zoom_percent(&mut self, zoom_percent: u32) -> bool {
        let clamped = zoom_percent.clamp(MIN_ZOOM_PERCENT, MAX_ZOOM_PERCENT);
        if self.zoom_percent == clamped {
            return false;
        }
        self.zoom_percent = clamped;
        true
    }

    pub fn step_zoom(&mut self, delta: i32) {
        self.zoom_percent = if delta > 0 {
            ZOOM_STEPS
                .iter()
                .copied()
                .find(|&z| z > self.zoom_percent)
                .unwrap_or(MAX_ZOOM_PERCENT)
        } else if delta < 0 {
            ZOOM_STEPS
                .iter()
                .copied()
                .rfind(|&z| z < self.zoom_percent)
                .unwrap_or(MIN_ZOOM_PERCENT)
        } else {
            100
        };
        self.show_toast(format!("ZOOM: {}%", self.zoom_percent));
    }

    pub fn adjust_opacity(&mut self, delta: i32) {
        let next = (self.chassis_alpha as i32 + delta * 12).clamp(150, 255) as u8;
        self.chassis_alpha = next;
        let pct = (next as u32 * 100 + 127) / 255;
        self.show_toast(format!("OPACITY: {pct}%"));
    }

    pub fn cycle_auto_interval(&mut self) {
        let idx = AUTO_INTERVALS
            .iter()
            .position(|&v| v == self.auto_interval_secs)
            .unwrap_or(0);
        self.auto_interval_secs = AUTO_INTERVALS[(idx + 1) % AUTO_INTERVALS.len()];
        if self.auto_interval_secs == 0 {
            self.show_toast("AUTO-PROBE: OFF");
        } else {
            self.show_toast(format!("AUTO-PROBE: {}s", self.auto_interval_secs));
        }
    }

    pub fn toggle_manual_only(&mut self, server_idx: usize) {
        if let Some(rt) = self.runtimes.get_mut(server_idx) {
            rt.manual_only = !rt.manual_only;
            let mode = if rt.manual_only {
                "LAZY (PING)"
            } else {
                "AUTO"
            };
            self.show_toast(format!(
                "{}: {}",
                self.config.servers[server_idx].name, mode
            ));
            self.rebuild_layout();
        }
    }

    pub fn reload_config(&mut self, new_cfg: LoadedConfig) {
        let mut next_runtimes = Vec::with_capacity(new_cfg.servers.len());
        for spec in &new_cfg.servers {
            if let Some(prev_idx) = self
                .config
                .servers
                .iter()
                .position(|old| old.name == spec.name)
            {
                let mut rt = self.runtimes[prev_idx].clone();
                if spec.disabled {
                    rt.state = SemaphoreState::Disabled;
                } else if matches!(rt.state, SemaphoreState::Disabled) {
                    rt.state = SemaphoreState::Idle;
                }
                next_runtimes.push(rt);
            } else {
                next_runtimes.push(ServerRuntime::from_spec(spec));
            }
        }
        self.config = new_cfg;
        self.runtimes = next_runtimes;
        self.selected_node = None;
        self.hovered_node = None;
        self.inspector_tools_mode = false;
        self.inspector_tool_page = 0;
        self.tool_filter.clear();
        self.rebuild_layout();
    }

    pub fn visible_server_indices(&self) -> Vec<usize> {
        let mut out = Vec::new();
        for (i, srv) in self.config.servers.iter().enumerate() {
            if matches!(self.filter, FilterMode::Ahk) && !srv.is_ahk_ecosystem {
                continue;
            }
            out.push(i);
        }
        if out.is_empty() && matches!(self.filter, FilterMode::Ahk) {
            for i in 0..self.config.servers.len() {
                out.push(i);
            }
        }
        out
    }

    pub fn auto_probe_specs(&self, include_lazy: bool) -> Vec<ServerSpec> {
        self.visible_server_indices()
            .into_iter()
            .filter(|&i| {
                !self.config.servers[i].disabled && (include_lazy || !self.runtimes[i].manual_only)
            })
            .map(|i| self.config.servers[i].clone())
            .collect()
    }

    pub fn mark_visible_probing(&mut self, include_lazy: bool) {
        let indices = self.visible_server_indices();
        for idx in indices {
            if self.config.servers[idx].disabled {
                self.runtimes[idx].state = SemaphoreState::Disabled;
            } else if include_lazy || !self.runtimes[idx].manual_only {
                self.runtimes[idx].state = SemaphoreState::Probing;
                self.runtimes[idx].last_error.clear();
            }
        }
        self.probing_active = self
            .runtimes
            .iter()
            .any(|rt| matches!(rt.state, SemaphoreState::Probing));
        self.rebuild_layout();
    }

    pub fn mark_single_probing(&mut self, server_idx: usize) {
        if let Some(rt) = self.runtimes.get_mut(server_idx) {
            if self.config.servers[server_idx].disabled {
                rt.state = SemaphoreState::Disabled;
            } else {
                rt.state = SemaphoreState::Probing;
                rt.last_error.clear();
                self.probing_active = true;
            }
            self.rebuild_layout();
        }
    }

    pub fn set_local_hashes(&mut self, checks: Vec<LocalHashCheck>) {
        let prev = self.hash_state;
        self.local_hashes = checks;
        self.rebuild_layout();
        if !matches!(prev, HashMatchState::Mismatch)
            && matches!(self.hash_state, HashMatchState::Mismatch)
        {
            self.alert_flash_ticks = 45;
            self.show_toast("ALERT: SHA-256 MISMATCH");
        }
    }

    pub fn set_hub_hashes(&mut self, hashes: Vec<HubBinaryHash>) {
        self.hub_hashes = hashes;
        self.rebuild_layout();
    }

    pub fn mark_parity_running(&mut self) {
        self.parity_state = ParityState::Running;
        self.parity_results.clear();
    }

    pub fn set_parity_results(&mut self, results: Vec<ParityResult>) {
        let total = results.len();
        let ok_cnt = results.iter().filter(|r| r.ok).count();
        self.parity_state = if total == 0 {
            ParityState::Unknown
        } else if ok_cnt == total {
            ParityState::Ok
        } else if ok_cnt == 0 {
            ParityState::Diff
        } else {
            ParityState::Partial
        };
        self.parity_results = results;
        self.rebuild_layout();
    }

    pub fn set_live_hub(&mut self, info: Option<LiveHubInfo>) -> bool {
        if self.live_hub == info {
            return false;
        }
        self.live_hub = info;
        true
    }

    pub fn apply_update(&mut self, upd: ProbeUpdate) {
        let mut regression_alert: Option<String> = None;
        for (i, srv) in self.config.servers.iter().enumerate() {
            if srv.name == upd.server_name {
                let rt = &mut self.runtimes[i];
                let prev_state = rt.state;
                rt.state = upd.state;
                rt.rtt_ms = upd.rtt_ms;
                if !matches!(
                    upd.state,
                    SemaphoreState::Probing | SemaphoreState::Idle | SemaphoreState::Disabled
                ) {
                    rt.probe_total_count = rt.probe_total_count.saturating_add(1);
                    if matches!(upd.state, SemaphoreState::Ok | SemaphoreState::Degraded) {
                        rt.probe_ok_count = rt.probe_ok_count.saturating_add(1);
                    }
                }
                if matches!(prev_state, SemaphoreState::Ok | SemaphoreState::Degraded)
                    && matches!(upd.state, SemaphoreState::Error)
                {
                    regression_alert = Some(format!(
                        "ALERT: {} FAILED",
                        upd.server_name.to_ascii_uppercase()
                    ));
                }
                if let Some(ms) = upd.rtt_ms {
                    rt.rtt_min_ms = Some(rt.rtt_min_ms.map_or(ms, |m| m.min(ms)));
                    rt.rtt_max_ms = Some(rt.rtt_max_ms.map_or(ms, |m| m.max(ms)));
                    rt.rtt_history.push(ms);
                    if rt.rtt_history.len() > 24 {
                        rt.rtt_history.remove(0);
                    }
                }
                rt.protocol_version = upd.protocol_version;
                rt.server_name = upd.server_name_info;
                rt.server_version = upd.server_version_info;
                rt.tool_count = upd.tool_count;
                rt.tool_preview = upd.tool_preview;
                if !upd.all_tools.is_empty() {
                    rt.all_tools = upd.all_tools;
                }
                rt.last_error = upd.error;
                if let Some(tel) = upd.telemetry {
                    self.active_debug_sessions = tel.active_debug_sessions;
                    rt.telemetry = Some(tel);
                }
                break;
            }
        }
        if let Some(msg) = regression_alert {
            self.alert_flash_ticks = 45;
            self.show_toast(msg);
        }
        self.probing_active = self
            .runtimes
            .iter()
            .any(|rt| matches!(rt.state, SemaphoreState::Probing));

        if !self.probing_active {
            let visible = self.visible_server_indices();
            let mut sum = 0u32;
            let mut cnt = 0u32;
            for idx in visible {
                if let Some(ms) = self.runtimes[idx].rtt_ms {
                    sum += ms;
                    cnt += 1;
                }
            }
            if let Some(avg) = sum.checked_div(cnt) {
                self.host_rtt_history.push(avg);
                if self.host_rtt_history.len() > 24 {
                    self.host_rtt_history.remove(0);
                }
            }
        }

        self.rebuild_layout();
    }

    pub fn scroll_by(&mut self, delta: i32) {
        let next = (self.scroll_y + delta).clamp(0, self.max_scroll_y);
        if next != self.scroll_y {
            self.scroll_y = next;
            self.rebuild_layout();
        }
    }

    pub fn scroll_to_track_y(&mut self, chassis_y: i32) {
        if self.max_scroll_y <= 0 {
            return;
        }
        let ratio = (chassis_y - 78).clamp(0, 376) as i64;
        let next = ((ratio * self.max_scroll_y as i64 + 188) / 376) as i32;
        if next != self.scroll_y {
            self.scroll_y = next.clamp(0, self.max_scroll_y);
            self.rebuild_layout();
        }
    }

    pub fn ensure_selected_visible(&mut self) {
        if self.max_scroll_y <= 0 {
            return;
        }
        let Some(idx) = self.selected_node else {
            return;
        };
        let Some(node) = self.nodes.get(idx) else {
            return;
        };
        if !matches!(node.kind, NodeKind::McpServer) {
            return;
        }
        let top = node.rect.y;
        let bot = node.rect.y + node.rect.h;
        if top < 78 {
            self.scroll_by(top - 78);
        } else if bot > 454 {
            self.scroll_by(bot - 454);
        }
    }

    pub fn toggle_filter(&mut self) {
        self.filter = match self.filter {
            FilterMode::Ahk => FilterMode::All,
            FilterMode::All => FilterMode::Ahk,
        };
        self.scroll_y = 0;
        self.selected_node = None;
        self.inspector_tools_mode = false;
        self.inspector_tool_page = 0;
        self.tool_filter.clear();
        self.rebuild_layout();
    }

    pub fn diagnostic_text_for_selected(&self) -> String {
        let focus = self.selected_node.or(self.hovered_node).unwrap_or(0);
        let Some(node) = self.nodes.get(focus) else {
            return String::new();
        };
        let mut out = format!(
            "[{}] {} ({}) | {}",
            node.state.label(),
            node.name,
            node.transport_badge,
            node.target_display
        );
        if let Some(ms) = node.rtt_ms {
            out.push_str(&format!(" | rtt={ms}ms"));
        }
        if node.probe_total_count > 0 {
            out.push_str(&format!(
                " | up={}/{}",
                node.probe_ok_count, node.probe_total_count
            ));
            if let (Some(mn), Some(mx)) = (node.rtt_min_ms, node.rtt_max_ms) {
                out.push_str(&format!(" | min={mn}ms max={mx}ms"));
            }
        }
        if !node.protocol_version.is_empty() {
            out.push_str(&format!(" | protocol={}", node.protocol_version));
        }
        if !node.last_error.is_empty() {
            out.push_str(&format!(" | error={}", node.last_error));
        }
        if let Some(hst) = node.hash_state {
            out.push_str(&format!(" | hash=[{}] {}", hst.label(), node.hash_summary));
        }
        if !self.hash_diff_line.is_empty() {
            out.push_str(&format!(" | {}", self.hash_diff_line));
        }
        if !node.all_tools.is_empty() {
            out.push_str(&format!(
                " | tools({}): {}",
                node.all_tools.len(),
                node.all_tools.join(", ")
            ));
        }
        out
    }

    pub fn selected_binary_path(&self) -> Option<String> {
        let focus = self.selected_node.or(self.hovered_node).unwrap_or(0);
        if let Some(node) = self.nodes.get(focus) {
            if let Some(sidx) = node.server_idx
                && let TransportSpec::Stdio { command, .. } = &self.config.servers[sidx].transport
                && (command.contains('\\') || command.contains('/'))
            {
                return Some(command.clone());
            }
            if matches!(node.kind, NodeKind::OracleBank)
                && let Some(first) = self.config.oracles.first()
                && !first.path.is_empty()
            {
                return Some(first.path.clone());
            }
            if matches!(node.kind, NodeKind::RustBridge)
                && let Some(p) = &self.config.rust_ahk_path
            {
                return Some(p.clone());
            }
        }
        if !self.config.config_label.is_empty()
            && (self.config.config_label.contains('\\') || self.config.config_label.contains('/'))
        {
            return Some(self.config.config_label.clone());
        }
        None
    }

    pub fn rebuild_layout(&mut self) {
        self.nodes.clear();
        self.cables.clear();

        let visible = self.visible_server_indices();
        let stride = SERVER_CARD_H + SERVER_CARD_GAP;
        let content_h = if visible.is_empty() {
            0
        } else {
            visible.len() as i32 * stride - SERVER_CARD_GAP
        };
        let viewport_inner_h = 376;
        self.max_scroll_y = (content_h - viewport_inner_h).max(0);
        self.scroll_y = self.scroll_y.clamp(0, self.max_scroll_y);

        let (mut ok, mut warn, mut err, mut off) = (0, 0, 0, 0);
        let mut any_probing = false;
        let mut rtt_sum = 0u32;
        let mut rtt_cnt = 0u32;
        let mut total_tools = 0usize;

        for &idx in &visible {
            let rt = &self.runtimes[idx];
            total_tools += rt.tool_count;
            if let Some(ms) = rt.rtt_ms {
                rtt_sum += ms;
                rtt_cnt += 1;
            }
            match rt.state {
                SemaphoreState::Ok => ok += 1,
                SemaphoreState::Degraded => warn += 1,
                SemaphoreState::Probing => {
                    any_probing = true;
                    warn += 1;
                }
                SemaphoreState::Error => err += 1,
                SemaphoreState::Disabled | SemaphoreState::Idle => off += 1,
            }
        }
        self.count_ok = ok;
        self.count_warn = warn;
        self.count_err = err;
        self.count_off = off;

        let host_state = if any_probing {
            SemaphoreState::Probing
        } else if err > 0 && ok == 0 {
            SemaphoreState::Error
        } else if err > 0 || warn > 0 {
            SemaphoreState::Degraded
        } else if ok > 0 {
            SemaphoreState::Ok
        } else {
            SemaphoreState::Idle
        };

        let avg_rtt = rtt_sum.checked_div(rtt_cnt);

        let host_rect = Rect::new(24, 78, 210, 376);
        let mut host_out_jacks = Vec::with_capacity(visible.len());
        let jack_count = visible.len().max(1);
        for (slot, &sidx) in visible.iter().enumerate() {
            let jy = if jack_count == 1 {
                host_rect.y + 188
            } else {
                let top = host_rect.y + 72;
                let span = 276;
                top + (slot as i32 * span) / (jack_count as i32 - 1)
            };
            host_out_jacks.push(Jack {
                x: host_rect.x + host_rect.w,
                y: jy,
                is_input: false,
                state: self.runtimes[sidx].state,
            });
        }

        let host_sub = if self.config.config_label.is_empty() {
            String::from("IDE / AGENT JSON-RPC")
        } else {
            self.config.config_label.clone()
        };
        let host_target = format!("{} active | {} tools", ok + warn, total_tools);
        self.nodes.push(RackNode {
            id: String::from("host-bus"),
            name: String::from("MCP HOST BUS"),
            subtitle: host_sub,
            kind: NodeKind::HostBus,
            transport_badge: String::from("BUS"),
            state: host_state,
            rtt_ms: avg_rtt,
            protocol_version: String::from(crate::mcp::PROTOCOL_VERSION),
            tool_count: total_tools,
            tool_preview: Vec::new(),
            all_tools: Vec::new(),
            target_display: host_target,
            last_error: String::new(),
            hash_state: None,
            hash_summary: String::new(),
            detail_rows: Vec::new(),
            rect: host_rect,
            probe_btn: None,
            in_jacks: Vec::new(),
            out_jacks: host_out_jacks,
            server_idx: None,
            manual_only: false,
            probe_ok_count: 0,
            probe_total_count: 0,
            rtt_min_ms: None,
            rtt_max_ms: None,
        });

        let mut ahk_mcp_node: Option<usize> = None;
        let mut ahk_rust_node: Option<usize> = None;
        let mut ghydra_node: Option<usize> = None;
        let mut ahk_mcp_tel: Option<AhkMcpTelemetry> = None;
        let mut ahk_mcp_rt_state = SemaphoreState::Idle;
        let mut ahk_rust_rt_state = SemaphoreState::Idle;
        let mut ghydra_rt_state = SemaphoreState::Idle;
        let mut has_ref_mcp = false;

        for (slot, &sidx) in visible.iter().enumerate() {
            let srv = &self.config.servers[sidx];
            let rt = &self.runtimes[sidx];
            let card_y = 78 + (slot as i32) * stride - self.scroll_y;
            let card_rect = Rect::new(304, card_y, SERVER_CARD_W, SERVER_CARD_H);
            let probe_btn = Rect::new(card_rect.x + card_rect.w - 50, card_rect.y + 52, 40, 16);
            let jack_y = card_y + SERVER_CARD_H / 2;

            let low = srv.name.to_ascii_lowercase();
            let is_ahk_mcp = low == "ahk-mcp" || rt.server_name == "ahk-mcp";
            let is_ahk_rust = low == "ahk-rust" || low.contains("rust");
            let is_ghydra = low.contains("ghydra");

            let has_out = is_ahk_mcp || is_ahk_rust || is_ghydra;
            let out_jacks = if has_out {
                alloc::vec![Jack {
                    x: card_rect.x + card_rect.w,
                    y: jack_y,
                    is_input: false,
                    state: rt.state,
                }]
            } else {
                Vec::new()
            };

            let badge = match &srv.transport {
                TransportSpec::Stdio { .. } => "STDIO",
                TransportSpec::Http { .. } => "HTTP",
                TransportSpec::Tcp { .. } => "TCP",
            };

            let node_idx = self.nodes.len();
            self.nodes.push(RackNode {
                id: srv.name.clone(),
                name: srv.name.clone(),
                subtitle: srv.source.clone(),
                kind: NodeKind::McpServer,
                transport_badge: String::from(badge),
                state: rt.state,
                rtt_ms: rt.rtt_ms,
                protocol_version: rt.protocol_version.clone(),
                tool_count: rt.tool_count,
                tool_preview: rt.tool_preview.clone(),
                all_tools: rt.all_tools.clone(),
                target_display: sanitize_display_target(srv),
                last_error: rt.last_error.clone(),
                hash_state: None,
                hash_summary: String::new(),
                detail_rows: Vec::new(),
                rect: card_rect,
                probe_btn: Some(probe_btn),
                in_jacks: alloc::vec![Jack {
                    x: card_rect.x,
                    y: jack_y,
                    is_input: true,
                    state: rt.state,
                }],
                out_jacks,
                server_idx: Some(sidx),
                manual_only: rt.manual_only,
                probe_ok_count: rt.probe_ok_count,
                probe_total_count: rt.probe_total_count,
                rtt_min_ms: rt.rtt_min_ms,
                rtt_max_ms: rt.rtt_max_ms,
            });

            let cable_lbl = if let Some(ms) = rt.rtt_ms {
                format!("{badge} {ms}ms")
            } else {
                String::from(badge)
            };
            self.cables.push(PatchCable {
                src_node: 0,
                src_jack: slot,
                dst_node: node_idx,
                dst_jack: 0,
                kind: CableKind::JsonRpc,
                state: rt.state,
                bidirectional: false,
                label: cable_lbl,
            });

            if is_ahk_mcp {
                ahk_mcp_node = Some(node_idx);
                ahk_mcp_rt_state = rt.state;
                if let Some(t) = &rt.telemetry {
                    ahk_mcp_tel = Some(t.clone());
                }
            }
            if is_ahk_rust {
                ahk_rust_node = Some(node_idx);
                ahk_rust_rt_state = rt.state;
                if srv.reference_mcp.is_some() {
                    has_ref_mcp = true;
                }
            }
            if is_ghydra {
                ghydra_node = Some(node_idx);
                ghydra_rt_state = rt.state;
            }
        }

        let oracle_rect = Rect::new(686, 78, 250, 158);
        let mut oracle_rows = Vec::new();
        let mut oracle_state = SemaphoreState::Idle;
        let mut oracle_sub = String::from("AUTO-DISCOVERY");
        self.hash_diff_line.clear();

        if let Some(tel) = &ahk_mcp_tel {
            let mut sha_oracles = 0usize;
            let mut aux_oracles = 0usize;
            let mut matched = 0usize;
            let mut mismatched = 0usize;
            for o in &tel.oracles {
                if !o.is_sha_tracked() {
                    aux_oracles += 1;
                    continue;
                }
                sha_oracles += 1;
                let local = self.local_hashes.iter().find(|lh| lh.name == o.name);
                let disk_bad = local
                    .map(|lh| lh.missing || (!lh.expected_sha256.is_empty() && !lh.matched))
                    .unwrap_or(false);
                if o.checksum_matched && !disk_bad {
                    matched += 1;
                } else if disk_bad || !o.expected_sha256.is_empty() {
                    mismatched += 1;
                    if self.hash_diff_line.is_empty() {
                        if let Some(lh) = local {
                            if lh.missing {
                                self.hash_diff_line =
                                    format!("MISSING {}: file not found on disk", o.name);
                            } else {
                                let exp =
                                    lh.expected_sha256.get(..8).unwrap_or(&lh.expected_sha256);
                                let act = lh.actual_sha256.get(..8).unwrap_or(&lh.actual_sha256);
                                self.hash_diff_line =
                                    format!("DIFF {}: exp {exp}.. != got {act}..", o.name);
                            }
                        } else {
                            let exp = o.expected_sha256.get(..8).unwrap_or(&o.expected_sha256);
                            let act = o.sha256.get(..8).unwrap_or(&o.sha256);
                            self.hash_diff_line =
                                format!("DIFF {}: exp {exp}.. != got {act}..", o.name);
                        }
                    }
                }
            }
            self.hash_total = sha_oracles;
            self.hash_matched = matched;
            self.hash_mismatched = mismatched;
            self.hash_state = if sha_oracles == 0 {
                HashMatchState::Unknown
            } else if mismatched > 0 {
                HashMatchState::Mismatch
            } else if matched == sha_oracles {
                HashMatchState::Matched
            } else {
                HashMatchState::Partial
            };

            for name in ["v1", "v2", "v2.1", "h-v1", "h-v2"] {
                let x64 = tel.oracles.iter().find(|x| x.name == name);
                let x86_name = format!("{name}-x86");
                let x86 = tel.oracles.iter().find(|x| x.name == x86_name);
                match (x64, x86) {
                    (Some(o), ox86) => {
                        let l64 = self.local_hashes.iter().find(|lh| lh.name == o.name);
                        let l86 = ox86
                            .and_then(|x| self.local_hashes.iter().find(|lh| lh.name == x.name));
                        let bad64 = l64
                            .map(|lh| lh.missing || (!lh.expected_sha256.is_empty() && !lh.matched))
                            .unwrap_or(false);
                        let bad86 = l86
                            .map(|lh| lh.missing || (!lh.expected_sha256.is_empty() && !lh.matched))
                            .unwrap_or(false);
                        let ok64 = o.checksum_matched && !bad64;
                        let ok86 = ox86.map(|x| x.checksum_matched && !bad86).unwrap_or(true);
                        let both_matched = ok64 && ok86;
                        let any_mismatch = bad64 || bad86;
                        let st = if both_matched {
                            SemaphoreState::Ok
                        } else if any_mismatch {
                            SemaphoreState::Error
                        } else {
                            SemaphoreState::Degraded
                        };
                        let hst = if both_matched {
                            HashMatchState::Matched
                        } else if any_mismatch {
                            HashMatchState::Mismatch
                        } else {
                            HashMatchState::Partial
                        };
                        let arch = if ox86.is_some() { "x64+x86" } else { "x64" };
                        let tag = if both_matched {
                            format!("{} {} SHA", o.version, arch)
                        } else if any_mismatch {
                            format!("{} {} DIFF", o.version, arch)
                        } else {
                            format!("{} {} LOC", o.version, arch)
                        };
                        oracle_rows.push((String::from(name), st, hst, tag));
                    }
                    (None, Some(o)) => {
                        let l86 = self.local_hashes.iter().find(|lh| lh.name == o.name);
                        let bad = l86
                            .map(|lh| lh.missing || (!lh.expected_sha256.is_empty() && !lh.matched))
                            .unwrap_or(false);
                        let st = if o.checksum_matched && !bad {
                            SemaphoreState::Ok
                        } else if bad {
                            SemaphoreState::Error
                        } else {
                            SemaphoreState::Degraded
                        };
                        let hst = if o.checksum_matched && !bad {
                            HashMatchState::Matched
                        } else if bad {
                            HashMatchState::Mismatch
                        } else {
                            HashMatchState::Partial
                        };
                        oracle_rows.push((
                            String::from(name),
                            st,
                            hst,
                            format!("{} x86", o.version),
                        ));
                    }
                    (None, None) => {
                        oracle_rows.push((
                            String::from(name),
                            SemaphoreState::Disabled,
                            HashMatchState::Unknown,
                            String::from("MISSING"),
                        ));
                    }
                }
            }
            oracle_state = if sha_oracles == 0 {
                if aux_oracles > 0 {
                    SemaphoreState::Ok
                } else {
                    SemaphoreState::Degraded
                }
            } else if mismatched > 0 {
                SemaphoreState::Error
            } else if matched == sha_oracles {
                SemaphoreState::Ok
            } else {
                SemaphoreState::Degraded
            };
            oracle_sub = if aux_oracles > 0 {
                format!("{matched}/{sha_oracles} LIVE VERIFIED (+{aux_oracles} AUX)")
            } else {
                format!("{matched}/{sha_oracles} LIVE VERIFIED")
            };
        } else if !self.local_hashes.is_empty() {
            let total_oracles = self.local_hashes.len();
            let matched = self
                .local_hashes
                .iter()
                .filter(|x| !x.missing && x.matched)
                .count();
            let mut mismatched = 0usize;
            for lh in &self.local_hashes {
                if !lh.expected_sha256.is_empty() && (lh.missing || !lh.matched) {
                    mismatched += 1;
                    if self.hash_diff_line.is_empty() {
                        if lh.missing {
                            self.hash_diff_line =
                                format!("MISSING {}: file not found on disk", lh.name);
                        } else {
                            let exp = lh.expected_sha256.get(..8).unwrap_or(&lh.expected_sha256);
                            let act = lh.actual_sha256.get(..8).unwrap_or(&lh.actual_sha256);
                            self.hash_diff_line =
                                format!("DIFF {}: exp {exp}.. != got {act}..", lh.name);
                        }
                    }
                }
            }
            self.hash_total = total_oracles;
            self.hash_matched = matched;
            self.hash_mismatched = mismatched;
            self.hash_state = if mismatched > 0 {
                HashMatchState::Mismatch
            } else if matched == total_oracles {
                HashMatchState::Matched
            } else if matched > 0 {
                HashMatchState::Partial
            } else if any_probing {
                HashMatchState::Checking
            } else {
                HashMatchState::Unknown
            };
            for name in ["v1", "v2", "v2.1", "h-v1", "h-v2"] {
                if let Some(o) = self.config.oracles.iter().find(|x| x.name == name) {
                    let lh = self.local_hashes.iter().find(|x| x.name == name);
                    let x86_name = format!("{name}-x86");
                    let lh86 = self.local_hashes.iter().find(|x| x.name == x86_name);
                    let ok64 = lh.map(|x| !x.missing && x.matched).unwrap_or(false);
                    let ok86 = lh86.map(|x| !x.missing && x.matched).unwrap_or(true);
                    let bad = lh.map(|x| x.missing || !x.matched).unwrap_or(false)
                        || lh86.map(|x| x.missing || !x.matched).unwrap_or(false);
                    let hst = if ok64 && ok86 {
                        HashMatchState::Matched
                    } else if bad {
                        HashMatchState::Mismatch
                    } else {
                        HashMatchState::Partial
                    };
                    oracle_rows.push((
                        String::from(name),
                        if any_probing {
                            SemaphoreState::Probing
                        } else {
                            SemaphoreState::Idle
                        },
                        hst,
                        format!("{} DISK", o.version),
                    ));
                }
            }
            oracle_sub = format!("{matched}/{total_oracles} DISK SHA-256");
        } else if !self.config.oracles.is_empty() {
            self.hash_total = self.config.oracles.len();
            self.hash_matched = 0;
            self.hash_mismatched = 0;
            self.hash_state = if any_probing {
                HashMatchState::Checking
            } else {
                HashMatchState::Unknown
            };
            for name in ["v1", "v2", "v2.1", "h-v1", "h-v2"] {
                if let Some(o) = self.config.oracles.iter().find(|x| x.name == name) {
                    oracle_rows.push((
                        String::from(name),
                        SemaphoreState::Idle,
                        self.hash_state,
                        format!("{} CFG", o.version),
                    ));
                }
            }
            oracle_sub = format!("{} IN ORACLES.JSON", self.config.oracles.len());
        } else {
            self.hash_total = 0;
            self.hash_matched = 0;
            self.hash_mismatched = 0;
            self.hash_state = if any_probing {
                HashMatchState::Checking
            } else {
                HashMatchState::Unknown
            };
        }

        let agg_hash_summary = if self.hash_total == 0 {
            String::from("NO ORACLE BINARIES")
        } else if self.hash_mismatched > 0 {
            format!(
                "{}/{} OK, {} DIFF",
                self.hash_matched, self.hash_total, self.hash_mismatched
            )
        } else {
            format!("{}/{} SHA-256 OK", self.hash_matched, self.hash_total)
        };

        if let Some(host_node) = self.nodes.get_mut(0) {
            host_node.hash_state = Some(self.hash_state);
            host_node.hash_summary = agg_hash_summary.clone();
        }
        if let Some(am_idx) = ahk_mcp_node
            && let Some(am_node) = self.nodes.get_mut(am_idx)
        {
            am_node.hash_state = Some(self.hash_state);
            am_node.hash_summary = agg_hash_summary.clone();
        }

        let oracle_node_idx = self.nodes.len();
        self.nodes.push(RackNode {
            id: String::from("oracle-bank"),
            name: String::from("VANILLA ORACLES"),
            subtitle: oracle_sub,
            kind: NodeKind::OracleBank,
            transport_badge: String::from("IPC+DBGP"),
            state: oracle_state,
            rtt_ms: None,
            protocol_version: ahk_mcp_tel
                .as_ref()
                .map(|t| format!("profile:{}", t.tool_profile))
                .unwrap_or_else(|| {
                    self.config
                        .tool_profile
                        .as_ref()
                        .map(|p| format!("profile:{p}"))
                        .unwrap_or_default()
                }),
            tool_count: oracle_rows.len(),
            tool_preview: Vec::new(),
            all_tools: Vec::new(),
            target_display: String::from("ahk-mcp-agent DLL + Isolated Desktop"),
            last_error: String::new(),
            hash_state: Some(self.hash_state),
            hash_summary: agg_hash_summary,
            detail_rows: oracle_rows,
            rect: oracle_rect,
            probe_btn: None,
            in_jacks: alloc::vec![Jack {
                x: oracle_rect.x,
                y: oracle_rect.y + oracle_rect.h / 2,
                is_input: true,
                state: oracle_state,
            }],
            out_jacks: Vec::new(),
            server_idx: None,
            manual_only: false,
            probe_ok_count: 0,
            probe_total_count: 0,
            rtt_min_ms: None,
            rtt_max_ms: None,
        });

        let has_upstreams = ahk_mcp_tel
            .as_ref()
            .map(|t| !t.upstreams.is_empty())
            .unwrap_or(false)
            || !self.config.upstreams.is_empty();

        let rust_h = if has_upstreams { 78 } else { 98 };
        let rust_rect = Rect::new(686, 244, 250, rust_h);
        let rust_state = if let Some(tel) = &ahk_mcp_tel {
            if tel.rust_ahk_connected {
                SemaphoreState::Ok
            } else if tel.rust_ahk_configured {
                if matches!(ahk_rust_rt_state, SemaphoreState::Ok) {
                    SemaphoreState::Ok
                } else {
                    SemaphoreState::Idle
                }
            } else {
                SemaphoreState::Disabled
            }
        } else if matches!(ahk_rust_rt_state, SemaphoreState::Ok) {
            SemaphoreState::Ok
        } else if self.config.rust_ahk_path.is_some() {
            SemaphoreState::Idle
        } else {
            SemaphoreState::Disabled
        };

        let rust_target = ahk_mcp_tel
            .as_ref()
            .filter(|t| !t.rust_ahk_path.is_empty())
            .map(|t| short_basename(&t.rust_ahk_path).to_string())
            .or_else(|| {
                self.config
                    .rust_ahk_path
                    .as_ref()
                    .map(|p| short_basename(p).to_string())
            })
            .unwrap_or_else(|| String::from("not configured"));

        let rust_sub = if has_ref_mcp {
            String::from("AHK_REFERENCE_MCP PEER")
        } else {
            String::from("RustAhkClient BRIDGE")
        };

        let rust_hash_state = ahk_mcp_tel.as_ref().and_then(|t| {
            if t.rust_ahk_sha256_pinned {
                Some(HashMatchState::Matched)
            } else {
                None
            }
        });
        let rust_node_idx = self.nodes.len();
        self.nodes.push(RackNode {
            id: String::from("rust-bridge"),
            name: String::from("RUST AHK BRIDGE"),
            subtitle: rust_sub,
            kind: NodeKind::RustBridge,
            transport_badge: String::from("PEER"),
            state: rust_state,
            rtt_ms: None,
            protocol_version: if has_ref_mcp {
                String::from("bidi:mcp")
            } else {
                String::from("stdio/tcp")
            },
            tool_count: 0,
            tool_preview: Vec::new(),
            all_tools: Vec::new(),
            target_display: rust_target,
            last_error: String::new(),
            hash_state: rust_hash_state,
            hash_summary: if rust_hash_state.is_some() {
                String::from("SHA-256 PINNED")
            } else {
                String::new()
            },
            detail_rows: Vec::new(),
            rect: rust_rect,
            probe_btn: None,
            in_jacks: alloc::vec![Jack {
                x: rust_rect.x,
                y: rust_rect.y + rust_rect.h / 2,
                is_input: true,
                state: rust_state,
            }],
            out_jacks: Vec::new(),
            server_idx: None,
            manual_only: false,
            probe_ok_count: 0,
            probe_total_count: 0,
            rtt_min_ms: None,
            rtt_max_ms: None,
        });

        let gh_y = rust_rect.y + rust_rect.h + 8;
        let gh_h = if has_upstreams { 62 } else { 100 };
        let ghydra_rect = Rect::new(686, gh_y, 250, gh_h);
        let (gh_state, gh_sub, gh_target) = if let Some(tel) = &ahk_mcp_tel {
            if tel.ghydra_connected {
                (
                    SemaphoreState::Ok,
                    String::from("REST ACTIVE"),
                    if tel.ghydra_program.is_empty() {
                        tel.ghydra_url.clone()
                    } else {
                        format!("{} ({})", tel.ghydra_program, tel.ghydra_url)
                    },
                )
            } else {
                (
                    SemaphoreState::Idle,
                    String::from("STANDBY (NO GHIDRA)"),
                    String::from("127.0.0.1:8192..8207"),
                )
            }
        } else if matches!(ghydra_rt_state, SemaphoreState::Ok) {
            (
                SemaphoreState::Ok,
                String::from("MCP READY"),
                String::from("bridge_mcp_hydra.py"),
            )
        } else {
            (
                SemaphoreState::Idle,
                String::from("OPTIONAL RE BRIDGE"),
                String::from("127.0.0.1:8192..8207"),
            )
        };

        let ghydra_node_idx = self.nodes.len();
        self.nodes.push(RackNode {
            id: String::from("ghydra-bridge"),
            name: String::from("GHYDRA REST BRIDGE"),
            subtitle: gh_sub,
            kind: NodeKind::GhydraBridge,
            transport_badge: String::from("HTTP"),
            state: gh_state,
            rtt_ms: None,
            protocol_version: String::from("HATEOAS"),
            tool_count: 0,
            tool_preview: Vec::new(),
            all_tools: Vec::new(),
            target_display: gh_target,
            last_error: String::new(),
            hash_state: None,
            hash_summary: String::new(),
            detail_rows: Vec::new(),
            rect: ghydra_rect,
            probe_btn: None,
            in_jacks: alloc::vec![Jack {
                x: ghydra_rect.x,
                y: ghydra_rect.y + ghydra_rect.h / 2,
                is_input: true,
                state: gh_state,
            }],
            out_jacks: Vec::new(),
            server_idx: None,
            manual_only: false,
            probe_ok_count: 0,
            probe_total_count: 0,
            rtt_min_ms: None,
            rtt_max_ms: None,
        });

        let mut upstream_node_idx = None;
        let mut upstream_state = SemaphoreState::Idle;
        if has_upstreams {
            let up_y = ghydra_rect.y + ghydra_rect.h + 8;
            let up_rect = Rect::new(686, up_y, 250, 454 - up_y);
            let (ust, usub, utarget) = if let Some(tel) = &ahk_mcp_tel {
                let conn = tel.upstreams.iter().filter(|u| u.connected).count();
                let tot = tel.upstreams.len();
                let tools_sum: usize = tel.upstreams.iter().map(|u| u.tool_count).sum();
                let st = if tot == 0 {
                    SemaphoreState::Idle
                } else if conn == tot {
                    SemaphoreState::Ok
                } else if conn > 0 {
                    SemaphoreState::Degraded
                } else {
                    SemaphoreState::Error
                };
                let names: Vec<String> = tel.upstreams.iter().map(|u| u.name.clone()).collect();
                (
                    st,
                    format!("{conn}/{tot} CONNECTED ({tools_sum} tools)"),
                    names.join(", "),
                )
            } else {
                let names: Vec<String> = self
                    .config
                    .upstreams
                    .iter()
                    .map(|u| u.name.clone())
                    .collect();
                (
                    SemaphoreState::Idle,
                    format!("{} CONFIGURED", names.len()),
                    names.join(", "),
                )
            };
            upstream_state = ust;
            let idx = self.nodes.len();
            self.nodes.push(RackNode {
                id: String::from("hub-upstreams"),
                name: String::from("HUB UPSTREAMS"),
                subtitle: usub,
                kind: NodeKind::UpstreamBank,
                transport_badge: String::from("AGGR"),
                state: ust,
                rtt_ms: None,
                protocol_version: String::from("prefix__tool"),
                tool_count: 0,
                tool_preview: Vec::new(),
                all_tools: Vec::new(),
                target_display: utarget,
                last_error: String::new(),
                hash_state: None,
                hash_summary: String::new(),
                detail_rows: Vec::new(),
                rect: up_rect,
                probe_btn: None,
                in_jacks: alloc::vec![Jack {
                    x: up_rect.x,
                    y: up_rect.y + up_rect.h / 2,
                    is_input: true,
                    state: ust,
                }],
                out_jacks: Vec::new(),
                server_idx: None,
                manual_only: false,
                probe_ok_count: 0,
                probe_total_count: 0,
                rtt_min_ms: None,
                rtt_max_ms: None,
            });
            upstream_node_idx = Some(idx);
        }

        if let Some(am) = ahk_mcp_node {
            self.cables.push(PatchCable {
                src_node: am,
                src_jack: 0,
                dst_node: oracle_node_idx,
                dst_jack: 0,
                kind: CableKind::OracleExec,
                state: combine_cable_state(ahk_mcp_rt_state, oracle_state),
                bidirectional: false,
                label: String::from("IPC+DBGP"),
            });
            self.cables.push(PatchCable {
                src_node: am,
                src_jack: 0,
                dst_node: rust_node_idx,
                dst_jack: 0,
                kind: CableKind::PeerBridge,
                state: combine_cable_state(ahk_mcp_rt_state, rust_state),
                bidirectional: has_ref_mcp,
                label: String::from(if has_ref_mcp {
                    "PEER MCP"
                } else {
                    "RustAhkClient"
                }),
            });
            self.cables.push(PatchCable {
                src_node: am,
                src_jack: 0,
                dst_node: ghydra_node_idx,
                dst_jack: 0,
                kind: CableKind::RestBridge,
                state: combine_cable_state(ahk_mcp_rt_state, gh_state),
                bidirectional: false,
                label: String::from("HATEOAS REST"),
            });
            if let Some(up_idx) = upstream_node_idx {
                self.cables.push(PatchCable {
                    src_node: am,
                    src_jack: 0,
                    dst_node: up_idx,
                    dst_jack: 0,
                    kind: CableKind::Upstream,
                    state: combine_cable_state(ahk_mcp_rt_state, upstream_state),
                    bidirectional: false,
                    label: String::from("AGGREGATOR"),
                });
            }
        }
        if let Some(ar) = ahk_rust_node {
            self.cables.push(PatchCable {
                src_node: ar,
                src_jack: 0,
                dst_node: rust_node_idx,
                dst_jack: 0,
                kind: CableKind::PeerBridge,
                state: combine_cable_state(ahk_rust_rt_state, rust_state),
                bidirectional: has_ref_mcp,
                label: String::from("AHK_REFERENCE_MCP"),
            });
        }
        if let Some(gh) = ghydra_node {
            self.cables.push(PatchCable {
                src_node: gh,
                src_jack: 0,
                dst_node: ghydra_node_idx,
                dst_jack: 0,
                kind: CableKind::RestBridge,
                state: combine_cable_state(ghydra_rt_state, gh_state),
                bidirectional: false,
                label: String::from("GHYDRA MCP"),
            });
        }
    }
}

fn combine_cable_state(a: SemaphoreState, b: SemaphoreState) -> SemaphoreState {
    if matches!(a, SemaphoreState::Error) || matches!(b, SemaphoreState::Error) {
        SemaphoreState::Error
    } else if matches!(a, SemaphoreState::Probing) || matches!(b, SemaphoreState::Probing) {
        SemaphoreState::Probing
    } else if matches!(a, SemaphoreState::Disabled) || matches!(b, SemaphoreState::Disabled) {
        SemaphoreState::Disabled
    } else if matches!(a, SemaphoreState::Ok) && matches!(b, SemaphoreState::Ok) {
        SemaphoreState::Ok
    } else if matches!(a, SemaphoreState::Degraded) || matches!(b, SemaphoreState::Degraded) {
        SemaphoreState::Degraded
    } else {
        SemaphoreState::Idle
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::parse_mcp_config_json;

    #[test]
    fn builds_patchbay_nodes_and_cables() {
        let cfg_raw = r#"{
            "mcpServers": {
                "ahk-mcp": { "command": "ahk-mcp.exe", "args": [] },
                "ahk-rust": { "command": "ahk.exe", "args": ["--mcp"], "env": { "AHK_REFERENCE_MCP": "ahk-mcp.exe" } },
                "github": { "command": "npx", "args": ["-y", "gh"] }
            }
        }"#;
        let servers = parse_mcp_config_json(cfg_raw, "test");
        let cfg = LoadedConfig {
            servers,
            ..Default::default()
        };
        let mut state = AppState::new(cfg, FilterMode::Ahk);
        assert_eq!(state.nodes.len(), 6);
        assert_eq!(state.cables.len(), 6);

        state.toggle_filter();
        assert_eq!(state.nodes.len(), 7);
    }

    #[test]
    fn tracks_binary_hash_match_states() {
        let cfg = LoadedConfig {
            servers: parse_mcp_config_json(
                r#"{"mcpServers":{"ahk-mcp":{"command":"ahk-mcp.exe","args":[]}}}"#,
                "test",
            ),
            ..Default::default()
        };
        let mut state = AppState::new(cfg, FilterMode::Ahk);
        assert_eq!(state.hash_state, HashMatchState::Unknown);

        state.set_local_hashes(alloc::vec![
            LocalHashCheck {
                name: String::from("v2"),
                matched: true,
                missing: false,
                actual_sha256: String::from("aa"),
                expected_sha256: String::from("aa"),
            },
            LocalHashCheck {
                name: String::from("v1"),
                matched: true,
                missing: false,
                actual_sha256: String::from("bb"),
                expected_sha256: String::from("bb"),
            },
        ]);
        assert_eq!(state.hash_state, HashMatchState::Matched);
        assert_eq!(state.hash_matched, 2);

        state.set_local_hashes(alloc::vec![
            LocalHashCheck {
                name: String::from("v2"),
                matched: true,
                missing: false,
                actual_sha256: String::from("aa"),
                expected_sha256: String::from("aa"),
            },
            LocalHashCheck {
                name: String::from("v1"),
                matched: false,
                missing: false,
                actual_sha256: String::from("cc"),
                expected_sha256: String::from("bb"),
            },
        ]);
        assert_eq!(state.hash_state, HashMatchState::Mismatch);
        assert_eq!(state.hash_mismatched, 1);
        assert!(state.hash_diff_line.contains("DIFF v1"));
    }

    #[test]
    fn reloads_config_preserving_runtime_history() {
        let cfg1 = parse_mcp_config_json(
            r#"{"mcpServers":{"ahk-mcp":{"command":"ahk-mcp.exe"},"old":{"command":"old.exe"}}}"#,
            "mcp1",
        );
        let loaded1 = LoadedConfig {
            servers: cfg1,
            config_label: String::from("mcp1"),
            ..Default::default()
        };
        let mut state = AppState::new(loaded1, FilterMode::All);
        state.apply_update(ProbeUpdate {
            server_name: String::from("ahk-mcp"),
            state: SemaphoreState::Ok,
            rtt_ms: Some(42),
            protocol_version: String::from("2025-03-26"),
            server_name_info: String::from("ahk-mcp"),
            server_version_info: String::from("1.0"),
            tool_count: 8,
            tool_preview: Vec::new(),
            all_tools: alloc::vec![String::from("run")],
            error: String::new(),
            telemetry: None,
        });

        let cfg2 = parse_mcp_config_json(
            r#"{"mcpServers":{"ahk-mcp":{"command":"ahk-mcp.exe"},"new":{"command":"new.exe"}}}"#,
            "mcp2",
        );
        state.reload_config(LoadedConfig {
            servers: cfg2,
            config_label: String::from("mcp2"),
            ..Default::default()
        });
        assert_eq!(state.runtimes.len(), 2);
        assert_eq!(state.runtimes[0].rtt_history, alloc::vec![42]);
        assert_eq!(state.runtimes[0].tool_count, 8);
        assert_eq!(state.runtimes[1].state, SemaphoreState::Idle);
    }

    #[test]
    fn tracks_uptime_minmax_alert_flash_and_tool_filter() {
        let cfg = parse_mcp_config_json(
            r#"{"mcpServers":{"ahk-mcp":{"command":"ahk-mcp.exe"}}}"#,
            "mcp",
        );
        let mut state = AppState::new(
            LoadedConfig {
                servers: cfg,
                ..Default::default()
            },
            FilterMode::Ahk,
        );
        state.apply_update(ProbeUpdate {
            server_name: String::from("ahk-mcp"),
            state: SemaphoreState::Ok,
            rtt_ms: Some(15),
            protocol_version: String::new(),
            server_name_info: String::from("ahk-mcp"),
            server_version_info: String::from("1.0"),
            tool_count: 3,
            tool_preview: Vec::new(),
            all_tools: alloc::vec![
                String::from("check"),
                String::from("key_history"),
                String::from("run"),
            ],
            error: String::new(),
            telemetry: None,
        });
        state.apply_update(ProbeUpdate {
            server_name: String::from("ahk-mcp"),
            state: SemaphoreState::Error,
            rtt_ms: Some(90),
            protocol_version: String::new(),
            server_name_info: String::new(),
            server_version_info: String::new(),
            tool_count: 0,
            tool_preview: Vec::new(),
            all_tools: Vec::new(),
            error: String::from("boom"),
            telemetry: None,
        });
        let rt = &state.runtimes[0];
        assert_eq!(rt.probe_ok_count, 1);
        assert_eq!(rt.probe_total_count, 2);
        assert_eq!(rt.rtt_min_ms, Some(15));
        assert_eq!(rt.rtt_max_ms, Some(90));
        assert!(state.alert_flash_ticks > 0);
        assert!(state.toast_text.contains("ALERT"));

        state.tool_filter = String::from("KEY");
        assert_eq!(
            state.filtered_tools(&state.nodes[1]),
            alloc::vec!["key_history"]
        );
    }

    #[test]
    fn unpinned_companion_oracles_do_not_degrade_vanilla_sha_state() {
        let cfg = parse_mcp_config_json(
            r#"{"mcpServers":{"ahk-mcp":{"command":"ahk-mcp.exe"}}}"#,
            "mcp",
        );
        let mut state = AppState::new(
            LoadedConfig {
                servers: cfg,
                ..Default::default()
            },
            FilterMode::Ahk,
        );
        let tel = AhkMcpTelemetry {
            tool_profile: String::from("compact"),
            oracles: alloc::vec![
                crate::mcp::OracleInfo {
                    name: String::from("v2"),
                    version: String::from("2.0.35.0"),
                    bits: 64,
                    checksum_matched: true,
                    is_latest_checksum: true,
                    hash_overridden: false,
                    sha256: String::from("aa"),
                    expected_sha256: String::from("aa"),
                    path: String::from("C:\\oracles\\v2\\AutoHotkey64.exe"),
                },
                crate::mcp::OracleInfo {
                    name: String::from("keysharp"),
                    version: String::from("0.0.0.19"),
                    bits: 64,
                    checksum_matched: false,
                    is_latest_checksum: false,
                    hash_overridden: false,
                    sha256: String::from("bb"),
                    expected_sha256: String::new(),
                    path: String::from("C:\\Keysharp\\Keysharp.exe"),
                },
                crate::mcp::OracleInfo {
                    name: String::from("autoit"),
                    version: String::from("3.3.18.0"),
                    bits: 64,
                    checksum_matched: false,
                    is_latest_checksum: false,
                    hash_overridden: false,
                    sha256: String::from("cc"),
                    expected_sha256: String::new(),
                    path: String::from("C:\\Program Files (x86)\\AutoIt3\\AutoIt3_x64.exe"),
                },
            ],
            ..Default::default()
        };
        state.apply_update(ProbeUpdate {
            server_name: String::from("ahk-mcp"),
            state: SemaphoreState::Ok,
            rtt_ms: Some(25),
            protocol_version: String::from("2025-03-26"),
            server_name_info: String::from("ahk-mcp"),
            server_version_info: String::from("2.0.3"),
            tool_count: 9,
            tool_preview: Vec::new(),
            all_tools: Vec::new(),
            error: String::new(),
            telemetry: Some(tel),
        });
        assert_eq!(state.hash_state, HashMatchState::Matched);
        assert_eq!(state.hash_matched, 1);
        assert_eq!(state.hash_total, 1);
        assert_eq!(state.count_warn, 0);
        let oracle_node = state
            .nodes
            .iter()
            .find(|n| matches!(n.kind, NodeKind::OracleBank))
            .expect("oracle bank node");
        assert_eq!(oracle_node.state, SemaphoreState::Ok);
        assert!(oracle_node.subtitle.contains("(+2 AUX)"));
    }
}
