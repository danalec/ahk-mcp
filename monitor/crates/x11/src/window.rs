// SPDX-License-Identifier: AGPL-3.0-only

//! Floating X11 window driver for `ahk-mcp-monitor` (`#![no_std]`).

#![allow(non_upper_case_globals)]

use alloc::collections::VecDeque;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int, c_long, c_void};

use ahk_mcp_monitor_core::hit::{CursorKind, HitTarget, ResizeEdge, compute_resize, cursor_for};
use ahk_mcp_monitor_core::model::{MAX_ZOOM_PERCENT, MIN_ZOOM_PERCENT};
use ahk_mcp_monitor_core::raster::{Surface, device_pixels, model_pixels};

use crate::x::*;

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
    Resized(u32),
    ResizeEnded,
    Closed,
}

pub fn session_available() -> bool {
    if !available() {
        return false;
    }
    unsafe {
        let dpy = XOpenDisplay(core::ptr::null());
        if dpy.is_null() {
            return false;
        }
        XCloseDisplay(dpy);
        true
    }
}

pub fn post_wake(wake_fd: usize) {
    if wake_fd != 0 {
        let fd = wake_fd as c_int;
        let b = [1u8];
        unsafe {
            write(fd, b.as_ptr().cast::<c_void>(), 1);
        }
    }
}

#[derive(Clone, Copy)]
struct X11ResizeDrag {
    edge: ResizeEdge,
    start_root: (i32, i32),
    start_rect: (i32, i32, i32, i32),
    start_zoom: u32,
    sw: i32,
    sh: i32,
}

pub struct FloatingWindow {
    dpy: *mut Display,
    win: Window,
    gc: GC,
    wake_r: c_int,
    wake_w: c_int,
    wm_delete: Atom,
    net_wm_state: Atom,
    net_wm_above: Atom,
    arrow_cursor: Cursor,
    hand_cursor: Cursor,
    nwse_cursor: Cursor,
    nesw_cursor: Cursor,
    we_cursor: Cursor,
    ns_cursor: Cursor,
    cursor_kind: CursorKind,
    model_w: i32,
    model_h: i32,
    zoom_percent: u32,
    dragging: bool,
    resizing: Option<X11ResizeDrag>,
    drag_start_root: (i32, i32),
    win_pos: (i32, i32),
    sw: i32,
    sh: i32,
    last_click_ms: core::ffi::c_ulong,
    last_click_pos: (i32, i32),
    events: VecDeque<Event>,
    closed: bool,
}

impl FloatingWindow {
    pub fn new(title: &str, model_w: i32, model_h: i32, zoom_percent: u32) -> Result<Self, String> {
        if !available() {
            return Err(String::from("libX11.so.6 not available"));
        }
        unsafe {
            let dpy = XOpenDisplay(core::ptr::null());
            if dpy.is_null() {
                return Err(String::from("XOpenDisplay failed (no DISPLAY)"));
            }
            let screen = XDefaultScreen(dpy);
            let root = XDefaultRootWindow(dpy);
            let sw = XDisplayWidth(dpy, screen);
            let sh = XDisplayHeight(dpy, screen);

            let zp = zoom_percent.clamp(MIN_ZOOM_PERCENT, MAX_ZOOM_PERCENT);
            let dw = device_pixels(model_w as u32, zp) as i32;
            let dh = device_pixels(model_h as u32, zp) as i32;
            let wx = ((sw - dw) / 2).max(0);
            let wy = ((sh - dh) / 2).max(0);

            let win =
                XCreateSimpleWindow(dpy, root, wx, wy, dw as u32, dh as u32, 0, 0, 0x0014_161B);
            if win == 0 {
                XCloseDisplay(dpy);
                return Err(String::from("XCreateSimpleWindow failed"));
            }

            let mut title_c: Vec<u8> = title.bytes().collect();
            title_c.push(0);
            XStoreName(dpy, win, title_c.as_ptr().cast::<c_char>());

            // Borderless floating window via _MOTIF_WM_HINTS
            let motif_atom = XInternAtom(dpy, c"_MOTIF_WM_HINTS".as_ptr(), 0);
            if motif_atom != 0 {
                let hints: [c_long; 5] = [2, 0, 0, 0, 0]; // MWM_HINTS_DECORATIONS = 0
                XChangeProperty(
                    dpy,
                    win,
                    motif_atom,
                    motif_atom,
                    32,
                    PropModeReplace,
                    hints.as_ptr().cast::<u8>(),
                    5,
                );
            }

            let mut wm_delete = XInternAtom(dpy, c"WM_DELETE_WINDOW".as_ptr(), 0);
            if wm_delete != 0 {
                XSetWMProtocols(dpy, win, &mut wm_delete, 1);
            }
            let net_wm_state = XInternAtom(dpy, c"_NET_WM_STATE".as_ptr(), 0);
            let net_wm_above = XInternAtom(dpy, c"_NET_WM_STATE_ABOVE".as_ptr(), 0);

            XSelectInput(
                dpy,
                win,
                KeyPressMask
                    | ButtonPressMask
                    | ButtonReleaseMask
                    | PointerMotionMask
                    | LeaveWindowMask
                    | ExposureMask
                    | StructureNotifyMask,
            );

            let gc = XCreateGC(dpy, win, 0, core::ptr::null_mut());
            let arrow_cursor = XCreateFontCursor(dpy, XC_left_ptr);
            let hand_cursor = XCreateFontCursor(dpy, XC_hand2);
            let nwse_cursor = XCreateFontCursor(dpy, XC_bottom_right_corner);
            let nesw_cursor = XCreateFontCursor(dpy, XC_bottom_left_corner);
            let we_cursor = XCreateFontCursor(dpy, XC_sb_h_double_arrow);
            let ns_cursor = XCreateFontCursor(dpy, XC_sb_v_double_arrow);
            XDefineCursor(dpy, win, arrow_cursor);

            let mut fds = [0 as c_int; 2];
            if pipe2(fds.as_mut_ptr(), O_NONBLOCK | O_CLOEXEC) != 0 {
                fds = [-1, -1];
            }

            let w = Self {
                dpy,
                win,
                gc,
                wake_r: fds[0],
                wake_w: fds[1],
                wm_delete,
                net_wm_state,
                net_wm_above,
                arrow_cursor,
                hand_cursor,
                nwse_cursor,
                nesw_cursor,
                we_cursor,
                ns_cursor,
                cursor_kind: CursorKind::Arrow,
                model_w,
                model_h,
                zoom_percent: zp,
                dragging: false,
                resizing: None,
                drag_start_root: (0, 0),
                win_pos: (wx, wy),
                sw,
                sh,
                last_click_ms: 0,
                last_click_pos: (0, 0),
                events: VecDeque::with_capacity(64),
                closed: false,
            };
            w.set_topmost(true);
            Ok(w)
        }
    }

    pub fn show(&self) {
        unsafe {
            XMapRaised(self.dpy, self.win);
            XFlush(self.dpy);
        }
    }

    pub fn wake_handle(&self) -> usize {
        if self.wake_w > 0 {
            self.wake_w as usize
        } else {
            0
        }
    }

    pub fn scale(&self) -> u32 {
        self.zoom_percent
    }

    pub fn device_size(&self) -> (u32, u32) {
        (
            device_pixels(self.model_w as u32, self.zoom_percent),
            device_pixels(self.model_h as u32, self.zoom_percent),
        )
    }

    pub fn set_topmost(&self, pinned: bool) {
        if self.net_wm_state == 0 || self.net_wm_above == 0 {
            return;
        }
        unsafe {
            let root = XDefaultRootWindow(self.dpy);
            let mut ev = XEvent::default();
            let action = if pinned { 1 } else { 0 };
            set_client_message(
                &mut ev,
                self.win,
                self.net_wm_state,
                &[action, self.net_wm_above as c_long, 0, 1, 0],
            );
            XSendEvent(
                self.dpy,
                root,
                0,
                SubstructureRedirectMask | SubstructureNotifyMask,
                &mut ev,
            );
            XFlush(self.dpy);
        }
    }

    pub fn set_cursor(&mut self, kind: CursorKind) {
        if self.cursor_kind != kind {
            self.cursor_kind = kind;
            let cursor = match kind {
                CursorKind::Arrow => self.arrow_cursor,
                CursorKind::Hand => self.hand_cursor,
                CursorKind::SizeNwSe => self.nwse_cursor,
                CursorKind::SizeNeSw => self.nesw_cursor,
                CursorKind::SizeWe => self.we_cursor,
                CursorKind::SizeNs => self.ns_cursor,
            };
            unsafe {
                XDefineCursor(self.dpy, self.win, cursor);
            }
        }
    }

    pub fn resize_model(&mut self, model_w: i32, model_h: i32, zoom_percent: u32) {
        let zp = zoom_percent.clamp(MIN_ZOOM_PERCENT, MAX_ZOOM_PERCENT);
        if self.model_w == model_w && self.model_h == model_h && self.zoom_percent == zp {
            return;
        }
        self.model_w = model_w;
        self.model_h = model_h;
        self.zoom_percent = zp;
        let (dw, dh) = self.device_size();
        unsafe {
            XResizeWindow(self.dpy, self.win, dw.max(1), dh.max(1));
            XFlush(self.dpy);
        }
    }

    pub fn begin_drag(&mut self) {
        self.resizing = None;
        self.dragging = true;
        unsafe {
            XGrabPointer(
                self.dpy,
                self.win,
                0,
                (PointerMotionMask | ButtonReleaseMask) as u32,
                1,
                1,
                0,
                0,
                0,
            );
        }
    }

    pub fn begin_resize(&mut self, edge: ResizeEdge) {
        let (dw, dh) = self.device_size();
        self.dragging = false;
        self.set_cursor(cursor_for(Some(HitTarget::Resize(edge))));
        self.resizing = Some(X11ResizeDrag {
            edge,
            start_root: self.drag_start_root,
            start_rect: (
                self.win_pos.0,
                self.win_pos.1,
                self.win_pos.0 + dw as i32,
                self.win_pos.1 + dh as i32,
            ),
            start_zoom: self.zoom_percent,
            sw: self.sw,
            sh: self.sh,
        });
        unsafe {
            XGrabPointer(
                self.dpy,
                self.win,
                0,
                (PointerMotionMask | ButtonReleaseMask) as u32,
                1,
                1,
                0,
                0,
                0,
            );
        }
    }

    pub fn present(&mut self, surface: &Surface, bg_rgb: u32) {
        let w = surface.width as usize;
        let h = surface.height as usize;
        if w == 0 || h == 0 {
            return;
        }
        unsafe {
            let screen = XDefaultScreen(self.dpy);
            let visual = XDefaultVisual(self.dpy, screen);
            let depth = XDefaultDepth(self.dpy, screen) as u32;
            let bytes = w * h * 4;
            let buf = malloc_buf(bytes);
            if buf.is_null() {
                return;
            }
            let slice = core::slice::from_raw_parts_mut(buf.cast::<u32>(), w * h);
            surface.composite_opaque(slice, bg_rgb);
            let img = XCreateImage(
                self.dpy,
                visual,
                depth,
                ZPixmap,
                0,
                buf.cast::<c_char>(),
                w as u32,
                h as u32,
                32,
                (w * 4) as c_int,
            );
            if img.is_null() {
                free_buf(buf);
            } else {
                XPutImage(
                    self.dpy, self.win, self.gc, img, 0, 0, 0, 0, w as u32, h as u32,
                );
                XDestroyImage(img);
                XFlush(self.dpy);
            }
        }
    }

    pub fn next_event(&mut self) -> Option<Event> {
        loop {
            if let Some(ev) = self.events.pop_front() {
                return Some(ev);
            }
            if self.closed {
                return None;
            }
            self.pump_x_events(33);
            if self.events.is_empty() && !self.closed {
                self.events.push_back(Event::Tick);
            }
        }
    }

    pub fn drain_pending(&mut self, out: &mut Vec<Event>) {
        self.pump_x_events(0);
        while let Some(ev) = self.events.pop_front() {
            out.push(ev);
        }
    }

    fn pump_x_events(&mut self, timeout_ms: c_int) {
        unsafe {
            if XPending(self.dpy) == 0 && timeout_ms > 0 {
                let xfd = XConnectionNumber(self.dpy);
                let mut pfds = [
                    pollfd {
                        fd: xfd,
                        events: POLLIN,
                        revents: 0,
                    },
                    pollfd {
                        fd: self.wake_r,
                        events: POLLIN,
                        revents: 0,
                    },
                ];
                let nfds = if self.wake_r >= 0 { 2 } else { 1 };
                poll(pfds.as_mut_ptr(), nfds, timeout_ms);
                if self.wake_r >= 0 && (pfds[1].revents & POLLIN) != 0 {
                    let mut drain = [0u8; 32];
                    while read(
                        self.wake_r,
                        drain.as_mut_ptr().cast::<c_void>(),
                        drain.len(),
                    ) > 0
                    {}
                    if !matches!(self.events.back(), Some(Event::Wake)) {
                        self.events.push_back(Event::Wake);
                    }
                }
            }

            while XPending(self.dpy) > 0 {
                let mut ev = XEvent::default();
                XNextEvent(self.dpy, &mut ev);
                match ev_type(&ev) {
                    Expose => {
                        if !matches!(self.events.back(), Some(Event::Tick)) {
                            self.events.push_back(Event::Tick);
                        }
                    }
                    MotionNotify => {
                        let rx = ev_x_root(&ev);
                        let ry = ev_y_root(&ev);
                        if let Some(rz) = self.resizing {
                            let dx = rx - rz.start_root.0;
                            let dy = ry - rz.start_root.1;
                            let (new_zoom, nx, ny, dw, dh) = compute_resize(
                                rz.edge,
                                rz.start_rect,
                                rz.start_zoom,
                                dx,
                                dy,
                                self.model_w,
                                self.model_h,
                                100,
                                rz.sw,
                                rz.sh,
                            );
                            if new_zoom != self.zoom_percent || self.win_pos != (nx, ny) {
                                self.zoom_percent = new_zoom;
                                self.win_pos = (nx, ny);
                                XMoveResizeWindow(
                                    self.dpy,
                                    self.win,
                                    nx,
                                    ny,
                                    dw.max(1) as u32,
                                    dh.max(1) as u32,
                                );
                                XFlush(self.dpy);
                                if matches!(self.events.back(), Some(Event::Resized(_))) {
                                    self.events.pop_back();
                                }
                                self.events.push_back(Event::Resized(new_zoom));
                            }
                        } else if self.dragging {
                            let dx = rx - self.drag_start_root.0;
                            let dy = ry - self.drag_start_root.1;
                            self.drag_start_root = (rx, ry);
                            self.win_pos.0 += dx;
                            self.win_pos.1 += dy;
                            XMoveWindow(self.dpy, self.win, self.win_pos.0, self.win_pos.1);
                            XFlush(self.dpy);
                        } else {
                            let mx = model_pixels(ev_x(&ev), self.zoom_percent);
                            let my = model_pixels(ev_y(&ev), self.zoom_percent);
                            self.events.push_back(Event::MouseMove(mx, my));
                        }
                    }
                    LeaveNotify => {
                        self.events.push_back(Event::MouseLeave);
                    }
                    ButtonPress => {
                        let btn = ev_button(&ev);
                        let mx = model_pixels(ev_x(&ev), self.zoom_percent);
                        let my = model_pixels(ev_y(&ev), self.zoom_percent);
                        self.drag_start_root = (ev_x_root(&ev), ev_y_root(&ev));
                        let alt = (ev_state(&ev) & Mod1Mask) != 0;
                        match btn {
                            1 => {
                                let now = ev_time(&ev);
                                let dx = (mx - self.last_click_pos.0).abs();
                                let dy = (my - self.last_click_pos.1).abs();
                                if self.last_click_ms != 0
                                    && now.wrapping_sub(self.last_click_ms) <= 400
                                    && dx <= 6
                                    && dy <= 6
                                {
                                    self.last_click_ms = 0;
                                    self.events.push_back(Event::MouseDoubleClick(mx, my));
                                } else {
                                    self.last_click_ms = now;
                                    self.last_click_pos = (mx, my);
                                    self.events.push_back(Event::MouseDown(mx, my));
                                }
                            }
                            3 => self.events.push_back(Event::MouseRightDown(mx, my)),
                            4 => self.events.push_back(if alt {
                                Event::AltWheel(1)
                            } else {
                                Event::Wheel(-1)
                            }),
                            5 => self.events.push_back(if alt {
                                Event::AltWheel(-1)
                            } else {
                                Event::Wheel(1)
                            }),
                            _ => {}
                        }
                    }
                    ButtonRelease => {
                        if ev_button(&ev) == 1 && self.resizing.take().is_some() {
                            XUngrabPointer(self.dpy, 0);
                            self.events.push_back(Event::ResizeEnded);
                        } else if ev_button(&ev) == 1 && self.dragging {
                            self.dragging = false;
                            XUngrabPointer(self.dpy, 0);
                        }
                    }
                    KeyPress => {
                        let state = ev_state(&ev);
                        let ctrl = (state & ControlMask) != 0;
                        let sym = XLookupKeysym(&mut ev, 0);
                        let key = if ctrl {
                            match sym as u32 {
                                0x63 | 0x43 => Key::CtrlC,
                                0x73 | 0x53 => Key::CtrlS,
                                0x2B | 0x3D => Key::ZoomIn,
                                0x2D => Key::ZoomOut,
                                0x30 => Key::ZoomReset,
                                _ => Key::Other,
                            }
                        } else {
                            match sym {
                                XK_Escape => Key::Escape,
                                XK_Return => Key::Enter,
                                XK_BackSpace => Key::Backspace,
                                XK_Up => Key::Up,
                                XK_Down => Key::Down,
                                XK_Left => Key::Left,
                                XK_Right => Key::Right,
                                XK_Page_Up => Key::PageUp,
                                XK_Page_Down => Key::PageDown,
                                XK_Home => Key::Home,
                                XK_End => Key::End,
                                XK_Tab => Key::Tab,
                                XK_F5 => Key::Refresh,
                                _ => {
                                    let mut buf = [0 as c_char; 8];
                                    let n = XLookupString(
                                        &mut ev,
                                        buf.as_mut_ptr(),
                                        buf.len() as c_int,
                                        core::ptr::null_mut(),
                                        core::ptr::null_mut(),
                                    );
                                    if n == 1 && (buf[0] as u8) >= 0x20 {
                                        Key::Char((buf[0] as u8) as char)
                                    } else {
                                        Key::Other
                                    }
                                }
                            }
                        };
                        self.events.push_back(Event::Key(key));
                    }
                    ClientMessage
                        if self.wm_delete != 0 && ev_client_data0(&ev) == self.wm_delete =>
                    {
                        self.closed = true;
                        self.events.push_back(Event::Closed);
                    }
                    _ => {}
                }
            }
        }
    }
}

impl Drop for FloatingWindow {
    fn drop(&mut self) {
        unsafe {
            if self.wake_r >= 0 {
                close(self.wake_r);
            }
            if self.wake_w >= 0 {
                close(self.wake_w);
            }
            if self.arrow_cursor != 0 {
                XFreeCursor(self.dpy, self.arrow_cursor);
            }
            if self.hand_cursor != 0 {
                XFreeCursor(self.dpy, self.hand_cursor);
            }
            if self.nwse_cursor != 0 {
                XFreeCursor(self.dpy, self.nwse_cursor);
            }
            if self.nesw_cursor != 0 {
                XFreeCursor(self.dpy, self.nesw_cursor);
            }
            if self.we_cursor != 0 {
                XFreeCursor(self.dpy, self.we_cursor);
            }
            if self.ns_cursor != 0 {
                XFreeCursor(self.dpy, self.ns_cursor);
            }
            if !self.gc.is_null() {
                XFreeGC(self.dpy, self.gc);
            }
            if self.win != 0 {
                XDestroyWindow(self.dpy, self.win);
            }
            if !self.dpy.is_null() {
                XCloseDisplay(self.dpy);
            }
        }
    }
}
