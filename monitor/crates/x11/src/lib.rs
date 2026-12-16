// SPDX-License-Identifier: Apache-2.0

//! `#![no_std]` + `alloc` X11 floating window backend for `ahk-mcp-monitor`.
//!
//! Resolves `libX11.so.6` at runtime via `dlopen`/`dlsym` (zero `-lX11` link
//! dependency), modeled after `rgy-launcher-x11`.

#![no_std]

extern crate alloc;

#[cfg(any(target_os = "linux", target_os = "freebsd"))]
pub mod window;
#[cfg(any(target_os = "linux", target_os = "freebsd"))]
mod x;

#[cfg(any(target_os = "linux", target_os = "freebsd"))]
pub use window::{Event, FloatingWindow, Key, post_wake};

pub fn session_available() -> bool {
    #[cfg(any(target_os = "linux", target_os = "freebsd"))]
    {
        window::session_available()
    }
    #[cfg(not(any(target_os = "linux", target_os = "freebsd")))]
    {
        false
    }
}
