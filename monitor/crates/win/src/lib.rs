// SPDX-License-Identifier: AGPL-3.0-only

//! `#![no_std]` + `alloc` Win32 floating layered window backend for `ahk-mcp-monitor`.

#![no_std]
#![cfg(windows)]

extern crate alloc;

pub mod tray;
pub mod win;
pub mod window;

pub use window::{
    ContextAction, Event, FloatingWindow, Key, TrayCmd, WM_WAKE, copy_to_clipboard, open_path,
    post_wake, put_the_console_away,
};
