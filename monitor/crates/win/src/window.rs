// SPDX-License-Identifier: AGPL-3.0-only

//! Floating layered Win32 window for the VST patchbay monitor (`#![no_std]`).

use alloc::boxed::Box;
use alloc::collections::VecDeque;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::c_void;
use core::ptr::NonNull;

use ahk_mcp_monitor_core::hit::{CursorKind, HitTarget, ResizeEdge, compute_resize, cursor_for};
use ahk_mcp_monitor_core::model::{MAX_ZOOM_PERCENT, MIN_ZOOM_PERCENT};
use ahk_mcp_monitor_core::placement::{self, Anchor, WorkRect};
use ahk_mcp_monitor_core::raster::{SCALE_PERCENT, Surface, device_pixels, model_pixels};
use ahk_mcp_monitor_core::theme::ThemeId;

use crate::tray::{Tray, WM_TRAY, append_str, build_theme_menu};
use crate::win::*;

pub use crate::tray::TrayCmd;

pub const WM_WAKE: UINT = WM_APP + 1;
const TIMER_ANIM: usize = 1;
const ANIM_MS: u32 = 33;
const HOTKEY_TOGGLE_ID: i32 = 1;

const CLASS_NAME: &[u16] = &[
    b'A' as u16,
    b'h' as u16,
    b'k' as u16,
    b'M' as u16,
    b'c' as u16,
    b'p' as u16,
    b'P' as u16,
    b'a' as u16,
    b't' as u16,
    b'c' as u16,
    b'h' as u16,
    b'b' as u16,
    b'a' as u16,
    b'y' as u16,
    0,
];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ContextAction {
    Ping,
    Smoke,
    ToggleLazy,
    Copy,
    OpenFolder,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Key {
    Up,
    Down,
    Left,
    Right,
    PageUp,
    PageDown,
    Home,
    End,
    Tab,
    Enter,
    Backspace,
    Escape,
    Refresh,
    CtrlC,
    CtrlS,
    ZoomIn,
    ZoomOut,
    ZoomReset,
    Char(char),
    Other,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Event {
    Tick,
    Wake,
    MouseMove(i32, i32),
    MouseLeave,
    MouseDown(i32, i32),
    MouseDoubleClick(i32, i32),
    MouseRightDown(i32, i32),
    Wheel(i32),
    AltWheel(i32),
    Key(Key),
    HotkeyToggle,
    TrayToggle,
    TrayMenu,
    DragEnded,
    Resized(u32),
    ResizeEnded,
    Closed,
}

struct Layer {
    dc: HDC,
    bitmap: HANDLE,
    previous: HANDLE,
    bits: *mut u32,
    width: i32,
    height: i32,
}

impl Layer {
    fn new(width: i32, height: i32) -> Option<Self> {
        unsafe {
            let screen = GetDC(core::ptr::null_mut());
            if screen.is_null() {
                return None;
            }
            let dc = CreateCompatibleDC(screen);
            ReleaseDC(core::ptr::null_mut(), screen);
            if dc.is_null() {
                return None;
            }
            let (bitmap, bits, previous) = Self::alloc_dib(dc, width, height);
            if bitmap.is_null() {
                DeleteDC(dc);
                return None;
            }
            Some(Self {
                dc,
                bitmap,
                previous,
                bits,
                width,
                height,
            })
        }
    }

    fn alloc_dib(dc: HDC, width: i32, height: i32) -> (HANDLE, *mut u32, HANDLE) {
        let info = BitmapInfo {
            header: BitmapInfoHeader {
                size: core::mem::size_of::<BitmapInfoHeader>() as u32,
                width,
                height: -height,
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
        let mut raw: *mut c_void = core::ptr::null_mut();
        let bitmap = unsafe {
            CreateDIBSection(
                dc,
                &info,
                DIB_RGB_COLORS,
                &mut raw,
                core::ptr::null_mut(),
                0,
            )
        };
        let prev = if !bitmap.is_null() {
            unsafe { SelectObject(dc, bitmap) }
        } else {
            core::ptr::null_mut()
        };
        (bitmap, raw.cast::<u32>(), prev)
    }

    fn resize(&mut self, width: i32, height: i32) -> bool {
        if width <= 0 || height <= 0 {
            return false;
        }
        if width == self.width && height == self.height {
            return !self.bits.is_null();
        }
        unsafe {
            let (bitmap, bits, prev) = Self::alloc_dib(self.dc, width, height);
            if bitmap.is_null() || prev.is_null() || bits.is_null() {
                if !bitmap.is_null() {
                    DeleteObject(bitmap);
                }
                return false;
            }
            let old = core::mem::replace(&mut self.bitmap, bitmap);
            DeleteObject(old);
            self.bits = bits;
            self.width = width;
            self.height = height;
            true
        }
    }
}

impl Drop for Layer {
    fn drop(&mut self) {
        unsafe {
            if !self.previous.is_null() {
                SelectObject(self.dc, self.previous);
            }
            DeleteObject(self.bitmap);
            DeleteDC(self.dc);
        }
    }
}

#[derive(Clone, Copy)]
struct ResizeDrag {
    edge: ResizeEdge,
    start_cursor: POINT,
    start_rect: RECT,
    start_zoom: u32,
    max_w: i32,
    max_h: i32,
}

struct WindowState {
    events: VecDeque<Event>,
    screen_scale: u32,
    zoom_percent: u32,
    effective_scale: u32,
    model_w: i32,
    model_h: i32,
    dragging: bool,
    drag_offset: POINT,
    resizing: Option<ResizeDrag>,
    pending_pos: Option<POINT>,
    closed: bool,
    layered: bool,
    cursor: CursorKind,
    mouse_tracked: bool,
    arrow_cursor: HCURSOR,
    hand_hcursor: HCURSOR,
    nwse_cursor: HCURSOR,
    nesw_cursor: HCURSOR,
    we_cursor: HCURSOR,
    ns_cursor: HCURSOR,
    layer: Option<Layer>,
    tray_msg_created: UINT,
}

impl WindowState {
    fn hcursor_for(&self, kind: CursorKind) -> HCURSOR {
        match kind {
            CursorKind::Arrow => self.arrow_cursor,
            CursorKind::Hand => self.hand_hcursor,
            CursorKind::SizeNwSe => self.nwse_cursor,
            CursorKind::SizeNeSw => self.nesw_cursor,
            CursorKind::SizeWe => self.we_cursor,
            CursorKind::SizeNs => self.ns_cursor,
        }
    }
}

pub struct FloatingWindow {
    hwnd: HWND,
    state: NonNull<WindowState>,
    tray: Option<Tray>,
}

impl FloatingWindow {
    pub fn new(title: &str, model_w: i32, model_h: i32, zoom_percent: u32) -> Result<Self, String> {
        unsafe {
            if SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) == 0 {
                SetProcessDPIAware();
            }
        }
        register_class()?;

        let mut title16: Vec<u16> = title.encode_utf16().collect();
        title16.push(0);

        let arrow_cursor = unsafe { LoadCursorW(core::ptr::null_mut(), IDC_ARROW) };
        let hand_hcursor = unsafe { LoadCursorW(core::ptr::null_mut(), IDC_HAND) };
        let nwse_cursor = unsafe { LoadCursorW(core::ptr::null_mut(), IDC_SIZENWSE) };
        let nesw_cursor = unsafe { LoadCursorW(core::ptr::null_mut(), IDC_SIZENESW) };
        let we_cursor = unsafe { LoadCursorW(core::ptr::null_mut(), IDC_SIZEWE) };
        let ns_cursor = unsafe { LoadCursorW(core::ptr::null_mut(), IDC_SIZENS) };
        let init_zoom = zoom_percent.clamp(MIN_ZOOM_PERCENT, MAX_ZOOM_PERCENT);

        let raw = Box::into_raw(Box::new(WindowState {
            events: VecDeque::with_capacity(64),
            screen_scale: SCALE_PERCENT,
            zoom_percent: init_zoom,
            effective_scale: SCALE_PERCENT,
            model_w,
            model_h,
            dragging: false,
            drag_offset: POINT::default(),
            resizing: None,
            pending_pos: None,
            closed: false,
            layered: true,
            cursor: CursorKind::Arrow,
            mouse_tracked: false,
            arrow_cursor,
            hand_hcursor,
            nwse_cursor,
            nesw_cursor,
            we_cursor,
            ns_cursor,
            layer: None,
            tray_msg_created: 0,
        }));
        let state = NonNull::new(raw).ok_or_else(|| String::from("oom allocating window state"))?;

        unsafe {
            let hwnd = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
                CLASS_NAME.as_ptr(),
                title16.as_ptr(),
                WS_POPUP,
                0,
                0,
                model_w,
                model_h,
                core::ptr::null_mut(),
                core::ptr::null_mut(),
                GetModuleHandleW(core::ptr::null()),
                state.as_ptr().cast::<c_void>(),
            );
            if hwnd.is_null() {
                drop(Box::from_raw(state.as_ptr()));
                return Err(format!("CreateWindowExW failed ({})", GetLastError()));
            }
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, state.as_ptr() as isize);

            let dpi = GetDpiForWindow(hwnd);
            let screen_scale = if dpi >= 96 {
                (dpi * 100 + 48) / 96
            } else {
                SCALE_PERCENT
            };
            let eff_scale = ((screen_scale * init_zoom) + 50) / 100;
            let dev_w = device_pixels(model_w as u32, eff_scale) as i32;
            let dev_h = device_pixels(model_h as u32, eff_scale) as i32;

            {
                let st = &mut *state.as_ptr();
                st.screen_scale = screen_scale;
                st.effective_scale = eff_scale;
                st.layer = Layer::new(dev_w, dev_h);
            }

            let mut cursor = POINT::default();
            GetCursorPos(&mut cursor);
            let mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
            let mut mi = MONITORINFO {
                cbSize: core::mem::size_of::<MONITORINFO>() as u32,
                rcMonitor: RECT::default(),
                rcWork: RECT::default(),
                dwFlags: 0,
            };
            let (wx, wy) = if GetMonitorInfoW(mon, &mut mi) != 0 {
                let area_w = mi.rcWork.right - mi.rcWork.left;
                let area_h = mi.rcWork.bottom - mi.rcWork.top;
                (
                    mi.rcWork.left + (area_w - dev_w) / 2,
                    mi.rcWork.top + (area_h - dev_h) / 2,
                )
            } else {
                (100, 100)
            };

            SetWindowPos(hwnd, HWND_TOPMOST, wx, wy, dev_w, dev_h, SWP_NOACTIVATE);
            SetTimer(hwnd, TIMER_ANIM, ANIM_MS, core::ptr::null_mut());
            // Global hotkey Ctrl+Alt+M to toggle visibility
            RegisterHotKey(
                hwnd,
                HOTKEY_TOGGLE_ID,
                MOD_CONTROL | MOD_ALT | MOD_NOREPEAT,
                0x4D,
            );

            let tray = Tray::new(hwnd, 0x0038_C8FF, "AHK-MCP Patchbay Monitor");
            if let Some(t) = &tray {
                (*state.as_ptr()).tray_msg_created = t.taskbar_created_msg();
            }

            Ok(Self { hwnd, state, tray })
        }
    }

    pub fn show(&self) {
        unsafe {
            ShowWindow(self.hwnd, SW_SHOW);
        }
    }

    pub fn set_visible(&self, visible: bool) {
        unsafe {
            ShowWindow(self.hwnd, if visible { SW_SHOW } else { SW_HIDE });
            if visible {
                SetForegroundWindow(self.hwnd);
            }
        }
    }

    pub fn is_visible(&self) -> bool {
        unsafe { IsWindowVisible(self.hwnd) != 0 }
    }

    pub fn scale(&self) -> u32 {
        unsafe { (*self.state.as_ptr()).effective_scale }
    }

    pub fn device_size(&self) -> (u32, u32) {
        unsafe {
            let st = &*self.state.as_ptr();
            (
                device_pixels(st.model_w as u32, st.effective_scale),
                device_pixels(st.model_h as u32, st.effective_scale),
            )
        }
    }

    pub fn wake_handle(&self) -> usize {
        self.hwnd as usize
    }

    pub fn set_topmost(&self, pinned: bool) {
        let insert_after = if pinned { HWND_TOPMOST } else { HWND_NOTOPMOST };
        unsafe {
            SetWindowPos(
                self.hwnd,
                insert_after,
                0,
                0,
                0,
                0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE,
            );
        }
    }

    pub fn set_cursor(&mut self, kind: CursorKind) {
        unsafe {
            let st = &mut *self.state.as_ptr();
            if st.cursor != kind {
                st.cursor = kind;
                SetCursor(st.hcursor_for(kind));
            }
        }
    }

    pub fn resize_model(&mut self, model_w: i32, model_h: i32, zoom_percent: u32) {
        unsafe {
            let (dev_w, dev_h) = {
                let st = &mut *self.state.as_ptr();
                let zp = zoom_percent.clamp(MIN_ZOOM_PERCENT, MAX_ZOOM_PERCENT);
                let eff = ((st.screen_scale * zp) + 50) / 100;
                st.pending_pos = None;
                if st.model_w == model_w && st.model_h == model_h && st.effective_scale == eff {
                    return;
                }
                st.model_w = model_w;
                st.model_h = model_h;
                st.zoom_percent = zp;
                st.effective_scale = eff;
                let dev_w = device_pixels(model_w as u32, eff) as i32;
                let dev_h = device_pixels(model_h as u32, eff) as i32;
                if let Some(layer) = st.layer.as_mut() {
                    let _ = layer.resize(dev_w, dev_h);
                }
                (dev_w, dev_h)
            };
            let mut wr = RECT::default();
            GetWindowRect(self.hwnd, &mut wr);
            let mon = MonitorFromWindow(self.hwnd, MONITOR_DEFAULTTONEAREST);
            let mut mi = MONITORINFO {
                cbSize: core::mem::size_of::<MONITORINFO>() as u32,
                rcMonitor: RECT::default(),
                rcWork: RECT::default(),
                dwFlags: 0,
            };
            let (nx, ny) = if GetMonitorInfoW(mon, &mut mi) != 0 {
                (
                    wr.left.clamp(
                        mi.rcWork.left,
                        (mi.rcWork.right - dev_w).max(mi.rcWork.left),
                    ),
                    wr.top
                        .clamp(mi.rcWork.top, (mi.rcWork.bottom - dev_h).max(mi.rcWork.top)),
                )
            } else {
                (wr.left, wr.top)
            };
            SetWindowPos(
                self.hwnd,
                core::ptr::null_mut(),
                nx,
                ny,
                dev_w,
                dev_h,
                SWP_NOZORDER | SWP_NOACTIVATE,
            );
        }
    }

    pub fn restore_placement(&mut self, placements: &[(String, Anchor)]) {
        unsafe {
            let mon = MonitorFromWindow(self.hwnd, MONITOR_DEFAULTTONEAREST);
            let Some(key) = monitor_key(mon) else {
                return;
            };
            let Some((_, anchor)) = placements.iter().find(|(k, _)| *k == key) else {
                return;
            };
            let mut mi = MONITORINFO {
                cbSize: core::mem::size_of::<MONITORINFO>() as u32,
                rcMonitor: RECT::default(),
                rcWork: RECT::default(),
                dwFlags: 0,
            };
            if GetMonitorInfoW(mon, &mut mi) == 0 {
                return;
            }
            let (dw, dh) = self.device_size();
            let b = placement::restore(
                WorkRect {
                    left: mi.rcWork.left,
                    top: mi.rcWork.top,
                    right: mi.rcWork.right,
                    bottom: mi.rcWork.bottom,
                },
                dw as i32,
                dh as i32,
                *anchor,
            );
            SetWindowPos(
                self.hwnd,
                core::ptr::null_mut(),
                b.x,
                b.y,
                b.width,
                b.height,
                SWP_NOZORDER | SWP_NOACTIVATE,
            );
        }
    }

    pub fn current_placement(&self) -> Option<(String, Anchor)> {
        unsafe {
            let mon = MonitorFromWindow(self.hwnd, MONITOR_DEFAULTTONEAREST);
            let key = monitor_key(mon)?;
            let mut mi = MONITORINFO {
                cbSize: core::mem::size_of::<MONITORINFO>() as u32,
                rcMonitor: RECT::default(),
                rcWork: RECT::default(),
                dwFlags: 0,
            };
            let mut wr = RECT::default();
            if GetMonitorInfoW(mon, &mut mi) == 0 || GetWindowRect(self.hwnd, &mut wr) == 0 {
                return None;
            }
            let st = &*self.state.as_ptr();
            let (corner, size) = if let Some(p) = st.pending_pos {
                (
                    (p.x, p.y),
                    (
                        device_pixels(st.model_w as u32, st.effective_scale) as i32,
                        device_pixels(st.model_h as u32, st.effective_scale) as i32,
                    ),
                )
            } else {
                ((wr.left, wr.top), (wr.right - wr.left, wr.bottom - wr.top))
            };
            let anchor = placement::anchor_of(
                WorkRect {
                    left: mi.rcWork.left,
                    top: mi.rcWork.top,
                    right: mi.rcWork.right,
                    bottom: mi.rcWork.bottom,
                },
                corner,
                size,
            );
            Some((key, anchor))
        }
    }

    pub fn update_tray(&mut self, status_rgb: u32, tip: &str) {
        if let Some(t) = self.tray.as_mut() {
            t.update(status_rgb, tip);
        }
    }

    pub fn show_tray_menu(&self, compact: bool, current_theme: ThemeId) -> Option<TrayCmd> {
        self.tray
            .as_ref()
            .and_then(|t| t.show_menu(self.is_visible(), compact, current_theme))
    }

    pub fn show_theme_menu(&self, current: ThemeId) -> Option<ThemeId> {
        unsafe {
            let menu = build_theme_menu(current);
            if menu.is_null() {
                return None;
            }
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
            if cmd >= 100 {
                ThemeId::ALL.get((cmd - 100) as usize).copied()
            } else {
                None
            }
        }
    }

    pub fn show_server_context_menu(&self, is_lazy: bool) -> Option<ContextAction> {
        unsafe {
            let menu = CreatePopupMenu();
            if menu.is_null() {
                return None;
            }
            append_str(menu, 1, "Ping Server Now");
            append_str(menu, 2, "Run Parity Smoke");
            append_str(
                menu,
                3,
                if is_lazy {
                    "Include in Auto-Probe"
                } else {
                    "Mark Lazy (Ping Only)"
                },
            );
            AppendMenuW(menu, MF_SEPARATOR, 0, core::ptr::null());
            append_str(menu, 4, "Copy Diagnostics");
            append_str(menu, 5, "Open Binary / Config Folder");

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
                1 => Some(ContextAction::Ping),
                2 => Some(ContextAction::Smoke),
                3 => Some(ContextAction::ToggleLazy),
                4 => Some(ContextAction::Copy),
                5 => Some(ContextAction::OpenFolder),
                _ => None,
            }
        }
    }

    pub fn begin_drag(&self) {
        unsafe {
            let mut cursor = POINT::default();
            let mut wr = RECT::default();
            if GetCursorPos(&mut cursor) != 0 && GetWindowRect(self.hwnd, &mut wr) != 0 {
                {
                    let st = &mut *self.state.as_ptr();
                    st.resizing = None;
                    st.dragging = true;
                    st.drag_offset = POINT {
                        x: cursor.x - wr.left,
                        y: cursor.y - wr.top,
                    };
                }
                SetCapture(self.hwnd);
            }
        }
    }

    pub fn begin_resize(&self, edge: ResizeEdge) {
        unsafe {
            let mut cursor = POINT::default();
            let mut wr = RECT::default();
            if GetCursorPos(&mut cursor) != 0 && GetWindowRect(self.hwnd, &mut wr) != 0 {
                let mon = MonitorFromWindow(self.hwnd, MONITOR_DEFAULTTONEAREST);
                let mut mi = MONITORINFO {
                    cbSize: core::mem::size_of::<MONITORINFO>() as u32,
                    rcMonitor: RECT::default(),
                    rcWork: RECT::default(),
                    dwFlags: 0,
                };
                let (max_w, max_h) = if GetMonitorInfoW(mon, &mut mi) != 0 {
                    (
                        (mi.rcWork.right - mi.rcWork.left).max(100),
                        (mi.rcWork.bottom - mi.rcWork.top).max(64),
                    )
                } else {
                    (0, 0)
                };
                {
                    let st = &mut *self.state.as_ptr();
                    let kind = cursor_for(Some(HitTarget::Resize(edge)));
                    st.dragging = false;
                    st.cursor = kind;
                    st.resizing = Some(ResizeDrag {
                        edge,
                        start_cursor: cursor,
                        start_rect: wr,
                        start_zoom: st.zoom_percent,
                        max_w,
                        max_h,
                    });
                    SetCursor(st.hcursor_for(kind));
                }
                SetCapture(self.hwnd);
            }
        }
    }

    pub fn present(&mut self, surface: &Surface) {
        unsafe {
            let st = &mut *self.state.as_ptr();
            let Some(layer) = st.layer.as_mut() else {
                return;
            };
            let w = surface.width as i32;
            let h = surface.height as i32;
            if !layer.resize(w, h) || layer.width != w || layer.height != h || layer.bits.is_null()
            {
                return;
            }
            let slice = core::slice::from_raw_parts_mut(layer.bits, (w * h) as usize);
            surface.to_premultiplied_bgra(slice);

            let pending = st.pending_pos.take();
            if st.layered {
                let screen = GetDC(core::ptr::null_mut());
                if screen.is_null() {
                    return;
                }
                let dest = if let Some(p) = pending {
                    p
                } else {
                    let mut rect = RECT::default();
                    GetWindowRect(self.hwnd, &mut rect);
                    POINT {
                        x: rect.left,
                        y: rect.top,
                    }
                };
                let size = Size {
                    width: w,
                    height: h,
                };
                let src = POINT { x: 0, y: 0 };
                let blend = BlendFunction {
                    operation: 0,
                    flags: 0,
                    constant_alpha: 255,
                    alpha_format: AC_SRC_ALPHA,
                };
                let ok = UpdateLayeredWindow(
                    self.hwnd, screen, &dest, &size, layer.dc, &src, 0, &blend, ULW_ALPHA,
                ) != 0;
                ReleaseDC(core::ptr::null_mut(), screen);
                if !ok {
                    st.layered = false;
                    let ex = GetWindowLongPtrW(self.hwnd, GWL_EXSTYLE) as u32;
                    SetWindowLongPtrW(self.hwnd, GWL_EXSTYLE, (ex & !WS_EX_LAYERED) as isize);
                    if let Some(p) = pending {
                        SetWindowPos(
                            self.hwnd,
                            core::ptr::null_mut(),
                            p.x,
                            p.y,
                            w,
                            h,
                            SWP_NOZORDER | SWP_NOACTIVATE,
                        );
                    }
                    InvalidateRect(self.hwnd, core::ptr::null(), 0);
                }
            } else {
                if let Some(p) = pending {
                    SetWindowPos(
                        self.hwnd,
                        core::ptr::null_mut(),
                        p.x,
                        p.y,
                        w,
                        h,
                        SWP_NOZORDER | SWP_NOACTIVATE,
                    );
                }
                InvalidateRect(self.hwnd, core::ptr::null(), 0);
            }
        }
    }

    pub fn next_event(&mut self) -> Option<Event> {
        loop {
            unsafe {
                let st = &mut *self.state.as_ptr();
                if let Some(ev) = st.events.pop_front() {
                    return Some(ev);
                }
                if st.closed {
                    return None;
                }
                let mut msg: MSG = core::mem::zeroed();
                let res = GetMessageW(&mut msg, core::ptr::null_mut(), 0, 0);
                if res <= 0 {
                    st.closed = true;
                    return Some(Event::Closed);
                }
                if st.tray_msg_created != 0
                    && msg.message == st.tray_msg_created
                    && let Some(t) = self.tray.as_mut()
                {
                    t.readd("AHK-MCP Patchbay Monitor");
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }

    pub fn drain_pending(&mut self, out: &mut Vec<Event>) {
        unsafe {
            let st = &mut *self.state.as_ptr();
            while let Some(ev) = st.events.pop_front() {
                out.push(ev);
            }
        }
    }
}

impl Drop for FloatingWindow {
    fn drop(&mut self) {
        self.tray = None;
        unsafe {
            UnregisterHotKey(self.hwnd, HOTKEY_TOGGLE_ID);
            KillTimer(self.hwnd, TIMER_ANIM);
            SetWindowLongPtrW(self.hwnd, GWLP_USERDATA, 0);
            DestroyWindow(self.hwnd);
            drop(Box::from_raw(self.state.as_ptr()));
        }
    }
}

pub fn post_wake(hwnd_raw: usize) {
    if hwnd_raw != 0 {
        unsafe {
            PostMessageW(hwnd_raw as HWND, WM_WAKE, 0, 0);
        }
    }
}

pub fn put_the_console_away() {
    unsafe {
        let cw = GetConsoleWindow();
        if cw.is_null() {
            return;
        }
        let mut pids = [0u32; 8];
        let count = GetConsoleProcessList(pids.as_mut_ptr(), pids.len() as u32);
        if count == 1 {
            FreeConsole();
        }
    }
}

pub fn copy_to_clipboard(text: &str) -> bool {
    let mut utf16: Vec<u16> = text.encode_utf16().collect();
    utf16.push(0);
    let bytes = utf16.len() * 2;
    unsafe {
        if OpenClipboard(core::ptr::null_mut()) == 0 {
            return false;
        }
        EmptyClipboard();
        let hmem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if hmem.is_null() {
            CloseClipboard();
            return false;
        }
        let ptr = GlobalLock(hmem).cast::<u16>();
        if ptr.is_null() {
            GlobalFree(hmem);
            CloseClipboard();
            return false;
        }
        core::ptr::copy_nonoverlapping(utf16.as_ptr(), ptr, utf16.len());
        GlobalUnlock(hmem);
        let ok = !SetClipboardData(CF_UNICODETEXT, hmem).is_null();
        if !ok {
            GlobalFree(hmem);
        }
        CloseClipboard();
        ok
    }
}

pub fn open_path(path: &str) -> bool {
    let dir = match path.rfind(['\\', '/']) {
        Some(idx) if idx > 0 => &path[..idx],
        _ => path,
    };
    let mut verb: Vec<u16> = "open".encode_utf16().collect();
    verb.push(0);
    let mut target: Vec<u16> = dir.encode_utf16().collect();
    target.push(0);
    unsafe {
        let res = ShellExecuteW(
            core::ptr::null_mut(),
            verb.as_ptr(),
            target.as_ptr(),
            core::ptr::null(),
            core::ptr::null(),
            SW_SHOWNORMAL,
        );
        (res as usize) > 32
    }
}

fn text_of(buffer: &[u16]) -> String {
    let len = buffer.iter().position(|&c| c == 0).unwrap_or(buffer.len());
    String::from_utf16_lossy(&buffer[..len])
}

fn monitor_key(monitor: HMONITOR) -> Option<String> {
    if monitor.is_null() {
        return None;
    }
    let mut info = MONITORINFOEXW {
        info: MONITORINFO {
            cbSize: core::mem::size_of::<MONITORINFOEXW>() as u32,
            rcMonitor: RECT::default(),
            rcWork: RECT::default(),
            dwFlags: 0,
        },
        szDevice: [0; 32],
    };
    if unsafe { GetMonitorInfoW(monitor, (&mut info as *mut MONITORINFOEXW).cast()) } == 0 {
        return None;
    }
    for index in 0..8 {
        let mut display = DISPLAY_DEVICEW {
            cb: core::mem::size_of::<DISPLAY_DEVICEW>() as u32,
            DeviceName: [0; 32],
            DeviceString: [0; 128],
            StateFlags: 0,
            DeviceID: [0; 128],
            DeviceKey: [0; 128],
        };
        let more = unsafe {
            EnumDisplayDevicesW(
                info.szDevice.as_ptr(),
                index,
                &mut display,
                EDD_GET_DEVICE_INTERFACE_NAME,
            )
        } != 0;
        if !more {
            break;
        }
        if (display.StateFlags & DISPLAY_DEVICE_ACTIVE) != 0 {
            let id = text_of(&display.DeviceID);
            if !id.is_empty() {
                return Some(id.to_ascii_lowercase());
            }
        }
    }
    let dev = text_of(&info.szDevice);
    if dev.is_empty() {
        None
    } else {
        Some(format!("device:{dev}"))
    }
}

fn register_class() -> Result<(), String> {
    unsafe {
        let hinst = GetModuleHandleW(core::ptr::null());
        let cursor = LoadCursorW(core::ptr::null_mut(), IDC_ARROW);
        let wc = WNDCLASSEXW {
            cbSize: core::mem::size_of::<WNDCLASSEXW>() as u32,
            style: CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS,
            lpfnWndProc: Some(wnd_proc),
            cbClsExtra: 0,
            cbWndExtra: 0,
            hInstance: hinst,
            hIcon: core::ptr::null_mut(),
            hCursor: cursor,
            hbrBackground: core::ptr::null_mut(),
            lpszMenuName: core::ptr::null(),
            lpszClassName: CLASS_NAME.as_ptr(),
            hIconSm: core::ptr::null_mut(),
        };
        if RegisterClassExW(&wc) == 0 {
            let err = GetLastError();
            if err != ERROR_CLASS_ALREADY_EXISTS {
                return Err(format!("RegisterClassExW failed ({err})"));
            }
        }
        Ok(())
    }
}

unsafe extern "system" fn wnd_proc(
    hwnd: HWND,
    msg: UINT,
    wparam: WPARAM,
    lparam: LPARAM,
) -> LRESULT {
    unsafe {
        let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut WindowState;
        if ptr.is_null() {
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
        let st = &mut *ptr;
        match msg {
            WM_ERASEBKGND => 1,
            WM_SETCURSOR => {
                if (lparam & 0xFFFF) == HTCLIENT {
                    SetCursor(st.hcursor_for(st.cursor));
                    return 1;
                }
                DefWindowProcW(hwnd, msg, wparam, lparam)
            }
            WM_PAINT => {
                let mut ps: PAINTSTRUCT = core::mem::zeroed();
                let hdc = BeginPaint(hwnd, &mut ps);
                if let Some(layer) = st.layer.as_ref() {
                    BitBlt(
                        hdc,
                        0,
                        0,
                        layer.width,
                        layer.height,
                        layer.dc,
                        0,
                        0,
                        SRCCOPY,
                    );
                }
                EndPaint(hwnd, &ps);
                0
            }
            WM_TIMER => {
                if wparam == TIMER_ANIM && !matches!(st.events.back(), Some(Event::Tick)) {
                    st.events.push_back(Event::Tick);
                }
                0
            }
            WM_WAKE => {
                if !matches!(st.events.back(), Some(Event::Wake)) {
                    st.events.push_back(Event::Wake);
                }
                0
            }
            WM_HOTKEY => {
                if wparam as i32 == HOTKEY_TOGGLE_ID {
                    st.events.push_back(Event::HotkeyToggle);
                }
                0
            }
            WM_TRAY => {
                let m = (lparam as u32) & 0xFFFF;
                if m == WM_LBUTTONUP {
                    st.events.push_back(Event::TrayToggle);
                } else if m == WM_RBUTTONUP {
                    st.events.push_back(Event::TrayMenu);
                }
                0
            }
            WM_MOUSEMOVE => {
                if let Some(rz) = st.resizing {
                    let mut cursor = POINT::default();
                    if GetCursorPos(&mut cursor) != 0 {
                        let dx = cursor.x - rz.start_cursor.x;
                        let dy = cursor.y - rz.start_cursor.y;
                        let (new_zoom, nx, ny, _, _) = compute_resize(
                            rz.edge,
                            (
                                rz.start_rect.left,
                                rz.start_rect.top,
                                rz.start_rect.right,
                                rz.start_rect.bottom,
                            ),
                            rz.start_zoom,
                            dx,
                            dy,
                            st.model_w,
                            st.model_h,
                            st.screen_scale,
                            rz.max_w,
                            rz.max_h,
                        );
                        let pos_changed = st.pending_pos.is_none_or(|p| p.x != nx || p.y != ny);
                        if new_zoom != st.zoom_percent || pos_changed {
                            st.zoom_percent = new_zoom;
                            st.effective_scale = ((st.screen_scale * new_zoom) + 50) / 100;
                            st.pending_pos = Some(POINT { x: nx, y: ny });
                            if matches!(st.events.back(), Some(Event::Resized(_))) {
                                st.events.pop_back();
                            }
                            st.events.push_back(Event::Resized(new_zoom));
                        }
                    }
                    return 0;
                }
                if st.dragging {
                    let mut cursor = POINT::default();
                    let drag_offset = st.drag_offset;
                    let model_w = st.model_w;
                    let eff = st.effective_scale;
                    if GetCursorPos(&mut cursor) != 0 {
                        let vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
                        let vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
                        let vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
                        let vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
                        let dev_w = device_pixels(model_w as u32, eff) as i32;
                        let nx = (cursor.x - drag_offset.x).clamp(vx - dev_w + 64, vx + vw - 64);
                        let ny = (cursor.y - drag_offset.y).clamp(vy, vy + vh - 40);
                        SetWindowPos(
                            hwnd,
                            core::ptr::null_mut(),
                            nx,
                            ny,
                            0,
                            0,
                            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE,
                        );
                    }
                    return 0;
                }
                if !st.mouse_tracked {
                    let mut tme = TRACKMOUSEEVENT {
                        cbSize: core::mem::size_of::<TRACKMOUSEEVENT>() as DWORD,
                        dwFlags: TME_LEAVE,
                        hwndTrack: hwnd,
                        dwHoverTime: 0,
                    };
                    if TrackMouseEvent(&mut tme) != 0 {
                        st.mouse_tracked = true;
                    }
                }
                let px = (lparam as u16 as i16) as i32;
                let py = ((lparam >> 16) as u16 as i16) as i32;
                let mx = model_pixels(px, st.effective_scale);
                let my = model_pixels(py, st.effective_scale);
                st.events.push_back(Event::MouseMove(mx, my));
                0
            }
            WM_MOUSELEAVE => {
                st.mouse_tracked = false;
                st.events.push_back(Event::MouseLeave);
                0
            }
            WM_LBUTTONDBLCLK => {
                let px = (lparam as u16 as i16) as i32;
                let py = ((lparam >> 16) as u16 as i16) as i32;
                let mx = model_pixels(px, st.effective_scale);
                let my = model_pixels(py, st.effective_scale);
                st.events.push_back(Event::MouseDoubleClick(mx, my));
                0
            }
            WM_LBUTTONDOWN => {
                let px = (lparam as u16 as i16) as i32;
                let py = ((lparam >> 16) as u16 as i16) as i32;
                let mx = model_pixels(px, st.effective_scale);
                let my = model_pixels(py, st.effective_scale);
                st.events.push_back(Event::MouseDown(mx, my));
                0
            }
            WM_RBUTTONDOWN => {
                let px = (lparam as u16 as i16) as i32;
                let py = ((lparam >> 16) as u16 as i16) as i32;
                let mx = model_pixels(px, st.effective_scale);
                let my = model_pixels(py, st.effective_scale);
                st.events.push_back(Event::MouseRightDown(mx, my));
                0
            }
            WM_LBUTTONUP | WM_CAPTURECHANGED => {
                let mut release = false;
                if st.resizing.take().is_some() {
                    st.events.push_back(Event::ResizeEnded);
                    release = true;
                }
                if st.dragging {
                    st.dragging = false;
                    st.events.push_back(Event::DragEnded);
                    release = true;
                }
                if release {
                    ReleaseCapture();
                }
                0
            }
            WM_MOUSEWHEEL => {
                let delta = ((wparam >> 16) as i16) as i32;
                let notches = if delta != 0 { delta / 120 } else { 0 };
                if notches != 0 {
                    let alt_down = (GetKeyState(VK_MENU) as u16 & 0x8000) != 0;
                    if alt_down {
                        st.events.push_back(Event::AltWheel(notches));
                    } else {
                        st.events.push_back(Event::Wheel(-notches));
                    }
                }
                0
            }
            WM_KEYDOWN => {
                let ctrl_down = (GetKeyState(VK_CONTROL) as u16 & 0x8000) != 0;
                let k = if ctrl_down {
                    match wparam {
                        VK_C => Some(Key::CtrlC),
                        VK_S => Some(Key::CtrlS),
                        VK_OEM_PLUS | VK_ADD => Some(Key::ZoomIn),
                        VK_OEM_MINUS | VK_SUBTRACT => Some(Key::ZoomOut),
                        VK_0 | VK_NUMPAD0 => Some(Key::ZoomReset),
                        _ => None,
                    }
                } else {
                    match wparam {
                        VK_ESCAPE => Some(Key::Escape),
                        VK_RETURN => Some(Key::Enter),
                        VK_BACK => Some(Key::Backspace),
                        VK_UP => Some(Key::Up),
                        VK_DOWN => Some(Key::Down),
                        VK_LEFT => Some(Key::Left),
                        VK_RIGHT => Some(Key::Right),
                        VK_PRIOR => Some(Key::PageUp),
                        VK_NEXT => Some(Key::PageDown),
                        VK_HOME => Some(Key::Home),
                        VK_END => Some(Key::End),
                        VK_TAB => Some(Key::Tab),
                        VK_F5 => Some(Key::Refresh),
                        _ => None,
                    }
                };
                if let Some(key) = k {
                    st.events.push_back(Event::Key(key));
                }
                0
            }
            WM_CHAR => {
                let ctrl_down = (GetKeyState(VK_CONTROL) as u16 & 0x8000) != 0;
                if !ctrl_down
                    && let Some(ch) = char::from_u32(wparam as u32)
                    && !ch.is_control()
                {
                    st.events.push_back(Event::Key(Key::Char(ch)));
                }
                0
            }
            WM_DPICHANGED => {
                let new_dpi = (wparam & 0xFFFF) as u32;
                let screen_scale = if new_dpi >= 96 {
                    (new_dpi * 100 + 48) / 96
                } else {
                    SCALE_PERCENT
                };
                st.screen_scale = screen_scale;
                let eff = ((screen_scale * st.zoom_percent) + 50) / 100;
                st.effective_scale = eff;
                let suggested = &*(lparam as *const RECT);
                let dev_w = device_pixels(st.model_w as u32, eff) as i32;
                let dev_h = device_pixels(st.model_h as u32, eff) as i32;
                SetWindowPos(
                    hwnd,
                    core::ptr::null_mut(),
                    suggested.left,
                    suggested.top,
                    dev_w,
                    dev_h,
                    SWP_NOZORDER | SWP_NOACTIVATE,
                );
                if !matches!(st.events.back(), Some(Event::Tick)) {
                    st.events.push_back(Event::Tick);
                }
                0
            }
            WM_CLOSE | WM_DESTROY => {
                st.closed = true;
                st.events.push_back(Event::Closed);
                PostQuitMessage(0);
                0
            }
            _ => DefWindowProcW(hwnd, msg, wparam, lparam),
        }
    }
}
