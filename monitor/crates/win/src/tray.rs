// SPDX-License-Identifier: Apache-2.0

//! Dynamic notification-area semaphore icon & popup menu (`#![no_std]`).

use alloc::vec::Vec;
use core::ffi::c_void;

use ahk_mcp_monitor_core::theme::ThemeId;

use crate::win::*;

pub const WM_TRAY: UINT = WM_APP + 2;
const ICON_ID: UINT = 1;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TrayCmd {
    ToggleVisible,
    ToggleCompact,
    ProbeAll,
    SmokeParity,
    SaveSnapshot,
    SetTheme(ThemeId),
    Exit,
}

pub struct Tray {
    hwnd: HWND,
    icon: HICON,
    taskbar_created: UINT,
    last_rgb: u32,
}

impl Tray {
    pub fn new(hwnd: HWND, rgb: u32, tip: &str) -> Option<Self> {
        let icon = create_semaphore_icon(rgb);
        if icon.is_null() {
            return None;
        }
        let mut msg_name: Vec<u16> = "TaskbarCreated".encode_utf16().collect();
        msg_name.push(0);
        let taskbar_created = unsafe { RegisterWindowMessageW(msg_name.as_ptr()) };

        let mut nid = build_nid(hwnd, icon, tip);
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        let ok = unsafe { Shell_NotifyIconW(NIM_ADD, &mut nid) } != 0;
        if !ok {
            unsafe { DestroyIcon(icon) };
            return None;
        }
        Some(Self {
            hwnd,
            icon,
            taskbar_created,
            last_rgb: rgb,
        })
    }

    pub fn taskbar_created_msg(&self) -> UINT {
        self.taskbar_created
    }

    pub fn readd(&mut self, tip: &str) {
        let mut nid = build_nid(self.hwnd, self.icon, tip);
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        unsafe {
            Shell_NotifyIconW(NIM_ADD, &mut nid);
        }
    }

    pub fn update(&mut self, rgb: u32, tip: &str) {
        if rgb != self.last_rgb {
            let new_icon = create_semaphore_icon(rgb);
            if !new_icon.is_null() {
                let old = core::mem::replace(&mut self.icon, new_icon);
                unsafe { DestroyIcon(old) };
                self.last_rgb = rgb;
            }
        }
        let mut nid = build_nid(self.hwnd, self.icon, tip);
        nid.uFlags = NIF_ICON | NIF_TIP;
        unsafe {
            Shell_NotifyIconW(NIM_MODIFY, &mut nid);
        }
    }

    pub fn show_menu(
        &self,
        visible: bool,
        compact: bool,
        current_theme: ThemeId,
    ) -> Option<TrayCmd> {
        unsafe {
            let menu = CreatePopupMenu();
            if menu.is_null() {
                return None;
            }
            let lbl_show = if visible {
                "Hide Window"
            } else {
                "Show Window"
            };
            let lbl_mode = if compact {
                "Full Patchbay Mode"
            } else {
                "Compact Mini-Rack"
            };
            append_str(menu, 1, lbl_show);
            append_str(menu, 2, lbl_mode);
            AppendMenuW(menu, MF_SEPARATOR, 0, core::ptr::null());
            append_str(menu, 3, "Probe All MCPs");
            append_str(menu, 4, "Run Parity Smoke");
            append_str(menu, 6, "Save Snapshot (BMP)");

            let theme_sub = build_theme_menu(current_theme);
            if !theme_sub.is_null() {
                AppendMenuW(menu, MF_SEPARATOR, 0, core::ptr::null());
                let mut label: Vec<u16> = "Theme".encode_utf16().collect();
                label.push(0);
                AppendMenuW(menu, MF_POPUP, theme_sub as usize, label.as_ptr());
            }

            AppendMenuW(menu, MF_SEPARATOR, 0, core::ptr::null());
            append_str(menu, 5, "Exit");

            let mut pt = POINT::default();
            GetCursorPos(&mut pt);
            SetForegroundWindow(self.hwnd);
            let cmd = TrackPopupMenu(
                menu,
                TPM_RIGHTBUTTON | TPM_RETURNCMD,
                pt.x,
                pt.y,
                0,
                self.hwnd,
                core::ptr::null(),
            );
            DestroyMenu(menu);
            match cmd {
                1 => Some(TrayCmd::ToggleVisible),
                2 => Some(TrayCmd::ToggleCompact),
                3 => Some(TrayCmd::ProbeAll),
                4 => Some(TrayCmd::SmokeParity),
                5 => Some(TrayCmd::Exit),
                6 => Some(TrayCmd::SaveSnapshot),
                id if id >= 100 => ThemeId::ALL
                    .get((id - 100) as usize)
                    .copied()
                    .map(TrayCmd::SetTheme),
                _ => None,
            }
        }
    }
}

pub(crate) fn build_theme_menu(current: ThemeId) -> HMENU {
    unsafe {
        let menu = CreatePopupMenu();
        if menu.is_null() {
            return menu;
        }
        for (idx, &t) in ThemeId::ALL.iter().enumerate() {
            let mut w: Vec<u16> = t.display_name().encode_utf16().collect();
            w.push(0);
            let flags = MF_STRING | if t == current { MF_CHECKED } else { 0 };
            AppendMenuW(menu, flags, 100 + idx, w.as_ptr());
        }
        menu
    }
}

impl Drop for Tray {
    fn drop(&mut self) {
        unsafe {
            let mut nid = build_nid(self.hwnd, self.icon, "");
            Shell_NotifyIconW(NIM_DELETE, &mut nid);
            if !self.icon.is_null() {
                DestroyIcon(self.icon);
            }
        }
    }
}

pub(crate) fn append_str(menu: HMENU, id: usize, text: &str) {
    let mut w: Vec<u16> = text.encode_utf16().collect();
    w.push(0);
    unsafe {
        AppendMenuW(menu, MF_STRING, id, w.as_ptr());
    }
}

fn build_nid(hwnd: HWND, icon: HICON, tip: &str) -> NOTIFYICONDATAW {
    let mut tip_buf = [0u16; 128];
    for (i, unit) in tip.encode_utf16().take(127).enumerate() {
        tip_buf[i] = unit;
    }
    NOTIFYICONDATAW {
        cbSize: core::mem::size_of::<NOTIFYICONDATAW>() as DWORD,
        hWnd: hwnd,
        uID: ICON_ID,
        uFlags: 0,
        uCallbackMessage: WM_TRAY,
        hIcon: icon,
        szTip: tip_buf,
        dwState: 0,
        dwStateMask: 0,
        szInfo: [0; 256],
        uVersion: 0,
        szInfoTitle: [0; 64],
        dwInfoFlags: 0,
        guidItem: GUID::default(),
        hBalloonIcon: core::ptr::null_mut(),
    }
}

/// Create a crisp 16x16 ARGB semaphore jewel icon in memory (`hbmMask` first, `hbmColor` second).
fn create_semaphore_icon(rgb: u32) -> HICON {
    let size = 16i32;
    let info = BitmapInfo {
        header: BitmapInfoHeader {
            size: core::mem::size_of::<BitmapInfoHeader>() as u32,
            width: size,
            height: -size, // top-down
            planes: 1,
            bits: 32,
            compression: BI_RGB,
            image_size: 0,
            x_pixels_per_meter: 0,
            y_pixels_per_meter: 0,
            colors_used: 0,
            colors_important: 0,
        },
        colors: [0; 1],
    };

    unsafe {
        let screen = GetDC(core::ptr::null_mut());
        if screen.is_null() {
            return core::ptr::null_mut();
        }
        let mut raw: *mut c_void = core::ptr::null_mut();
        let color_bmp = CreateDIBSection(
            screen,
            &info,
            DIB_RGB_COLORS,
            &mut raw,
            core::ptr::null_mut(),
            0,
        );
        ReleaseDC(core::ptr::null_mut(), screen);
        if color_bmp.is_null() || raw.is_null() {
            if !color_bmp.is_null() {
                DeleteObject(color_bmp);
            }
            return core::ptr::null_mut();
        }

        let pixels = core::slice::from_raw_parts_mut(raw.cast::<u32>(), (size * size) as usize);
        let lr = ((rgb >> 16) & 0xFF) as i32;
        let lg = ((rgb >> 8) & 0xFF) as i32;
        let lb = (rgb & 0xFF) as i32;

        for y in 0..size {
            for x in 0..size {
                let dx = (x as f32 + 0.5) - 8.0;
                let dy = (y as f32 + 0.5) - 8.0;
                let d2 = dx * dx + dy * dy;
                let px = if d2 <= 25.0 {
                    // Glowing LED core
                    let spec = ((x == 6 || x == 5) && (y == 6 || y == 5)) as i32;
                    if spec != 0 {
                        0xFF_FF_FF_FF
                    } else {
                        0xFF_00_00_00 | ((lr as u32) << 16) | ((lg as u32) << 8) | (lb as u32)
                    }
                } else if d2 <= 49.0 {
                    // Dark brushed bezel ring
                    0xFF_22_26_30
                } else if d2 <= 60.0 {
                    // Outer metallic rim
                    0xFF_4C_56_6A
                } else {
                    0x00_00_00_00
                };
                pixels[(y * size + x) as usize] = px;
            }
        }

        // 1-bpp AND mask (all zeros since color bitmap carries full alpha)
        let mask_bytes = [0u8; 32]; // 16 rows * 2 bytes per row
        let mask_bmp = CreateBitmap(size, size, 1, 1, mask_bytes.as_ptr().cast::<c_void>());
        let ii = ICONINFO {
            fIcon: 1,
            xHotspot: 0,
            yHotspot: 0,
            hbmMask: mask_bmp,
            hbmColor: color_bmp,
        };
        let icon = CreateIconIndirect(&ii);
        DeleteObject(color_bmp);
        if !mask_bmp.is_null() {
            DeleteObject(mask_bmp);
        }
        icon
    }
}
