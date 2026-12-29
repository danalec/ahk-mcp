// SPDX-License-Identifier: AGPL-3.0-only

//! Disk persistence for `PersistedSettings` (`state.json`).

use std::env;
use std::fs;
use std::path::PathBuf;

use ahk_mcp_monitor_core::placement::PersistedSettings;

pub fn settings_path() -> Option<PathBuf> {
    #[cfg(windows)]
    {
        if let Ok(dir) = env::var("LOCALAPPDATA").or_else(|_| env::var("APPDATA")) {
            return Some(
                PathBuf::from(dir)
                    .join("ahk-mcp-monitor")
                    .join("state.json"),
            );
        }
    }
    #[cfg(not(windows))]
    {
        if let Ok(xdg) = env::var("XDG_CONFIG_HOME") {
            return Some(
                PathBuf::from(xdg)
                    .join("ahk-mcp-monitor")
                    .join("state.json"),
            );
        }
        if let Ok(home) = env::var("HOME") {
            return Some(
                PathBuf::from(home)
                    .join(".config")
                    .join("ahk-mcp-monitor")
                    .join("state.json"),
            );
        }
    }
    None
}

pub fn load() -> PersistedSettings {
    let Some(path) = settings_path() else {
        return PersistedSettings::default();
    };
    match fs::read_to_string(path) {
        Ok(text) => PersistedSettings::from_json(&text),
        Err(_) => PersistedSettings::default(),
    }
}

pub fn modified_time() -> Option<std::time::SystemTime> {
    let path = settings_path()?;
    fs::metadata(path).ok()?.modified().ok()
}

pub fn save(settings: &PersistedSettings) {
    let Some(path) = settings_path() else {
        return;
    };
    if let Some(parent) = path.parent() {
        let _ = fs::create_dir_all(parent);
    }
    let _ = fs::write(path, settings.to_json());
}
