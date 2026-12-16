// SPDX-License-Identifier: Apache-2.0

//! Pure `#![no_std]` normalized per-monitor window placement & persisted settings.
//!
//! Modeled after `rgy-launcher-windows/src/placement.rs`: anchors are stored
//! normalized `0..=10_000` within each monitor's work area so they survive DPI,
//! resolution, and taskbar shifts cleanly.

use alloc::string::String;
use alloc::vec::Vec;

use crate::json::{self, JsonValue, to_json_string};
use crate::model::{MAX_ZOOM_PERCENT, MIN_ZOOM_PERCENT};
use crate::theme::{CHASSIS_ALPHA, ThemeId};

pub const ANCHOR_SCALE: u32 = 10_000;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Anchor {
    pub x: u32,
    pub y: u32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct WorkRect {
    pub left: i32,
    pub top: i32,
    pub right: i32,
    pub bottom: i32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Bounds {
    pub x: i32,
    pub y: i32,
    pub width: i32,
    pub height: i32,
}

fn ratio(value: i64, numerator: i64, denominator: i64) -> i64 {
    if denominator <= 0 {
        return 0;
    }
    (value * numerator + denominator / 2) / denominator
}

pub fn anchor_of(work: WorkRect, corner: (i32, i32), size: (i32, i32)) -> Anchor {
    let area_w = (i64::from(work.right) - i64::from(work.left)).max(0);
    let area_h = (i64::from(work.bottom) - i64::from(work.top)).max(0);
    let free_w = (area_w - i64::from(size.0)).max(0);
    let free_h = (area_h - i64::from(size.1)).max(0);
    let across = (i64::from(corner.0) - i64::from(work.left)).clamp(0, free_w);
    let down = (i64::from(corner.1) - i64::from(work.top)).clamp(0, free_h);
    let scale = i64::from(ANCHOR_SCALE);
    Anchor {
        x: ratio(across, scale, free_w) as u32,
        y: ratio(down, scale, free_h) as u32,
    }
}

pub fn restore(work: WorkRect, width: i32, height: i32, anchor: Anchor) -> Bounds {
    let area_w = (work.right - work.left).max(0);
    let area_h = (work.bottom - work.top).max(0);
    let width = width.clamp(0, area_w);
    let height = height.clamp(0, area_h);
    let scale = i64::from(ANCHOR_SCALE);
    let across = ratio(
        i64::from(area_w - width),
        i64::from(anchor.x.min(ANCHOR_SCALE)),
        scale,
    )
    .clamp(i64::from(i32::MIN), i64::from(i32::MAX)) as i32;
    let down = ratio(
        i64::from(area_h - height),
        i64::from(anchor.y.min(ANCHOR_SCALE)),
        scale,
    )
    .clamp(i64::from(i32::MIN), i64::from(i32::MAX)) as i32;
    Bounds {
        x: work.left.saturating_add(across),
        y: work.top.saturating_add(down),
        width,
        height,
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PersistedSettings {
    pub theme: ThemeId,
    pub compact: bool,
    pub pinned: bool,
    pub filter_all: bool,
    pub zoom_percent: u32,
    pub opacity: u8,
    pub auto_interval_secs: u64,
    pub placements: Vec<(String, Anchor)>,
    pub lazy_overrides: Vec<(String, bool)>,
}

impl Default for PersistedSettings {
    fn default() -> Self {
        Self {
            theme: ThemeId::Obsidian,
            compact: false,
            pinned: true,
            filter_all: false,
            zoom_percent: 100,
            opacity: CHASSIS_ALPHA,
            auto_interval_secs: 0,
            placements: Vec::new(),
            lazy_overrides: Vec::new(),
        }
    }
}

impl PersistedSettings {
    pub fn upsert_placement(&mut self, key: String, anchor: Anchor) {
        if let Some(existing) = self.placements.iter_mut().find(|(k, _)| *k == key) {
            existing.1 = anchor;
        } else {
            self.placements.push((key, anchor));
        }
    }

    pub fn to_json(&self) -> String {
        let mut pl_pairs = Vec::with_capacity(self.placements.len());
        for (k, a) in &self.placements {
            pl_pairs.push((
                k.clone(),
                JsonValue::Obj(alloc::vec![
                    (String::from("x"), JsonValue::Int(a.x as i64)),
                    (String::from("y"), JsonValue::Int(a.y as i64)),
                ]),
            ));
        }
        let mut lz_pairs = Vec::with_capacity(self.lazy_overrides.len());
        for (k, v) in &self.lazy_overrides {
            lz_pairs.push((k.clone(), JsonValue::Bool(*v)));
        }
        let root = JsonValue::Obj(alloc::vec![
            (
                String::from("theme"),
                JsonValue::Str(String::from(self.theme.name())),
            ),
            (String::from("compact"), JsonValue::Bool(self.compact)),
            (String::from("pinned"), JsonValue::Bool(self.pinned)),
            (String::from("filterAll"), JsonValue::Bool(self.filter_all)),
            (
                String::from("zoomPercent"),
                JsonValue::Int(self.zoom_percent as i64),
            ),
            (String::from("opacity"), JsonValue::Int(self.opacity as i64)),
            (
                String::from("autoIntervalSecs"),
                JsonValue::Int(self.auto_interval_secs as i64),
            ),
            (String::from("placements"), JsonValue::Obj(pl_pairs)),
            (String::from("lazyOverrides"), JsonValue::Obj(lz_pairs)),
        ]);
        to_json_string(&root)
    }

    pub fn from_json(text: &str) -> Self {
        let mut out = Self::default();
        let Ok(doc) = json::parse(text) else {
            return out;
        };
        if let Some(t) = doc.get("theme").and_then(JsonValue::as_str)
            && let Some(id) = ThemeId::from_name(t)
        {
            out.theme = id;
        }
        if let Some(v) = doc.get("compact").and_then(JsonValue::as_bool) {
            out.compact = v;
        }
        if let Some(v) = doc.get("pinned").and_then(JsonValue::as_bool) {
            out.pinned = v;
        }
        if let Some(v) = doc.get("filterAll").and_then(JsonValue::as_bool) {
            out.filter_all = v;
        }
        if let Some(v) = doc.get("zoomPercent").and_then(JsonValue::as_i64) {
            out.zoom_percent = (v as u32).clamp(MIN_ZOOM_PERCENT, MAX_ZOOM_PERCENT);
        }
        if let Some(v) = doc.get("opacity").and_then(JsonValue::as_i64) {
            out.opacity = (v as u8).clamp(150, 255);
        }
        if let Some(v) = doc.get("autoIntervalSecs").and_then(JsonValue::as_i64) {
            out.auto_interval_secs = (v.max(0)) as u64;
        }
        if let Some(obj) = doc.get("placements").and_then(JsonValue::as_obj) {
            for (k, val) in obj {
                let x = val.get("x").and_then(JsonValue::as_i64).unwrap_or(5000);
                let y = val.get("y").and_then(JsonValue::as_i64).unwrap_or(5000);
                out.placements.push((
                    k.clone(),
                    Anchor {
                        x: x.clamp(0, ANCHOR_SCALE as i64) as u32,
                        y: y.clamp(0, ANCHOR_SCALE as i64) as u32,
                    },
                ));
            }
        }
        if let Some(obj) = doc.get("lazyOverrides").and_then(JsonValue::as_obj) {
            for (k, val) in obj {
                if let Some(b) = val.as_bool() {
                    out.lazy_overrides.push((k.clone(), b));
                }
            }
        }
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn round_trips_persisted_settings_and_anchors() {
        let work = WorkRect {
            left: 0,
            top: 0,
            right: 1920,
            bottom: 1040,
        };
        let a = anchor_of(work, (480, 230), (960, 580));
        let b = restore(work, 960, 580, a);
        assert!((b.x - 480).abs() <= 1);
        assert!((b.y - 230).abs() <= 1);

        let mut cfg = PersistedSettings {
            theme: ThemeId::NordStudio,
            compact: true,
            zoom_percent: 115,
            opacity: 220,
            auto_interval_secs: 30,
            ..Default::default()
        };
        cfg.upsert_placement(String::from("mon0"), a);

        let raw = cfg.to_json();
        let back = PersistedSettings::from_json(&raw);
        assert_eq!(back, cfg);
    }

    #[test]
    fn persisted_settings_and_step_zoom_support_dragged_sizes() {
        use crate::config::LoadedConfig;
        use crate::model::{AppState, FilterMode, MAX_ZOOM_PERCENT, MIN_ZOOM_PERCENT};

        let small = PersistedSettings::from_json(r#"{"zoomPercent": 72}"#);
        assert_eq!(small.zoom_percent, 72);
        let large = PersistedSettings::from_json(r#"{"zoomPercent": 185}"#);
        assert_eq!(large.zoom_percent, 185);
        let clamped_low = PersistedSettings::from_json(r#"{"zoomPercent": 10}"#);
        assert_eq!(clamped_low.zoom_percent, MIN_ZOOM_PERCENT);
        let clamped_high = PersistedSettings::from_json(r#"{"zoomPercent": 999}"#);
        assert_eq!(clamped_high.zoom_percent, MAX_ZOOM_PERCENT);

        let mut state = AppState::new(LoadedConfig::default(), FilterMode::Ahk);
        assert!(state.set_zoom_percent(72));
        state.step_zoom(1);
        assert_eq!(state.zoom_percent, 80);
        assert!(state.set_zoom_percent(185));
        state.step_zoom(-1);
        assert_eq!(state.zoom_percent, 180);
        state.step_zoom(0);
        assert_eq!(state.zoom_percent, 100);
    }
}
