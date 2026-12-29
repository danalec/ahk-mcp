// SPDX-License-Identifier: AGPL-3.0-only

//! Runtime-resolved Xlib and libc FFI declarations (`#![no_std]`).

#![allow(
    non_snake_case,
    non_camel_case_types,
    non_upper_case_globals,
    clippy::upper_case_acronyms,
    dead_code
)]

use core::ffi::{c_char, c_int, c_long, c_uint, c_ulong, c_void};
use core::sync::atomic::{AtomicI8, Ordering};

pub type Display = c_void;
pub type Visual = c_void;
pub type GC = *mut c_void;
pub type XID = c_ulong;
pub type Window = XID;
pub type Drawable = XID;
pub type Atom = XID;
pub type Cursor = XID;
pub type KeySym = c_ulong;
pub type Bool = c_int;
pub type Status = c_int;

pub const ZPixmap: c_int = 2;
pub const CopyFromParent: c_int = 0;
pub const InputOutput: c_int = 1;
pub const PropModeReplace: c_int = 0;
pub const XA_ATOM: Atom = 4;
pub const POLLIN: i16 = 0x001;

pub const KeyPressMask: c_long = 1 << 0;
pub const ButtonPressMask: c_long = 1 << 2;
pub const ButtonReleaseMask: c_long = 1 << 3;
pub const LeaveWindowMask: c_long = 1 << 5;
pub const PointerMotionMask: c_long = 1 << 6;
pub const ExposureMask: c_long = 1 << 15;
pub const StructureNotifyMask: c_long = 1 << 17;
pub const SubstructureNotifyMask: c_long = 1 << 19;
pub const SubstructureRedirectMask: c_long = 1 << 20;

pub const KeyPress: c_int = 2;
pub const ButtonPress: c_int = 4;
pub const ButtonRelease: c_int = 5;
pub const MotionNotify: c_int = 6;
pub const LeaveNotify: c_int = 8;
pub const Expose: c_int = 12;
pub const ClientMessage: c_int = 33;

pub const ShiftMask: u32 = 1 << 0;
pub const ControlMask: u32 = 1 << 2;
pub const Mod1Mask: u32 = 1 << 3;

pub const XK_BackSpace: KeySym = 0xFF08;
pub const XK_Tab: KeySym = 0xFF09;
pub const XK_Return: KeySym = 0xFF0D;
pub const XK_Escape: KeySym = 0xFF1B;
pub const XK_Home: KeySym = 0xFF50;
pub const XK_Left: KeySym = 0xFF51;
pub const XK_Up: KeySym = 0xFF52;
pub const XK_Right: KeySym = 0xFF53;
pub const XK_Down: KeySym = 0xFF54;
pub const XK_Page_Up: KeySym = 0xFF55;
pub const XK_Page_Down: KeySym = 0xFF56;
pub const XK_End: KeySym = 0xFF57;
pub const XK_F5: KeySym = 0xFFC2;

pub const XC_bottom_left_corner: c_uint = 12;
pub const XC_bottom_right_corner: c_uint = 14;
pub const XC_hand2: c_uint = 60;
pub const XC_left_ptr: c_uint = 68;
pub const XC_sb_h_double_arrow: c_uint = 108;
pub const XC_sb_v_double_arrow: c_uint = 116;
pub const XC_top_left_corner: c_uint = 134;
pub const XC_top_right_corner: c_uint = 136;

#[cfg(target_os = "linux")]
pub const O_NONBLOCK: c_int = 0o4000;
#[cfg(target_os = "freebsd")]
pub const O_NONBLOCK: c_int = 0x0004;

#[cfg(target_os = "linux")]
pub const O_CLOEXEC: c_int = 0o2000000;
#[cfg(target_os = "freebsd")]
pub const O_CLOEXEC: c_int = 0x0010_0000;

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct XEvent {
    pub data: [c_ulong; 24],
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct pollfd {
    pub fd: c_int,
    pub events: i16,
    pub revents: i16,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct XSetWindowAttributes {
    pub background_pixmap: XID,
    pub background_pixel: c_ulong,
    pub border_pixmap: XID,
    pub border_pixel: c_ulong,
    pub bit_gravity: c_int,
    pub win_gravity: c_int,
    pub backing_store: c_int,
    pub backing_planes: c_ulong,
    pub backing_pixel: c_ulong,
    pub save_under: Bool,
    pub event_mask: c_long,
    pub do_not_propagate_mask: c_long,
    pub override_redirect: Bool,
    pub colormap: XID,
    pub cursor: Cursor,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
struct XButtonOrMotionEvent {
    type_: c_int,
    serial: c_ulong,
    send_event: Bool,
    display: *mut Display,
    window: Window,
    root: Window,
    subwindow: Window,
    time: c_ulong,
    x: c_int,
    y: c_int,
    x_root: c_int,
    y_root: c_int,
    state: c_uint,
    button: c_uint,
    same_screen: Bool,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
struct XClientMessageEvent {
    type_: c_int,
    serial: c_ulong,
    send_event: Bool,
    display: *mut Display,
    window: Window,
    message_type: Atom,
    format: c_int,
    data: [c_long; 5],
}

pub fn ev_type(e: &XEvent) -> c_int {
    unsafe { *(e as *const XEvent).cast::<c_int>() }
}
pub fn ev_x(e: &XEvent) -> i32 {
    unsafe { (*(e as *const XEvent).cast::<XButtonOrMotionEvent>()).x }
}
pub fn ev_y(e: &XEvent) -> i32 {
    unsafe { (*(e as *const XEvent).cast::<XButtonOrMotionEvent>()).y }
}
pub fn ev_x_root(e: &XEvent) -> i32 {
    unsafe { (*(e as *const XEvent).cast::<XButtonOrMotionEvent>()).x_root }
}
pub fn ev_y_root(e: &XEvent) -> i32 {
    unsafe { (*(e as *const XEvent).cast::<XButtonOrMotionEvent>()).y_root }
}
pub fn ev_state(e: &XEvent) -> u32 {
    unsafe { (*(e as *const XEvent).cast::<XButtonOrMotionEvent>()).state }
}
pub fn ev_button(e: &XEvent) -> u32 {
    unsafe { (*(e as *const XEvent).cast::<XButtonOrMotionEvent>()).button }
}
pub fn ev_client_data0(e: &XEvent) -> c_ulong {
    unsafe { (*(e as *const XEvent).cast::<XClientMessageEvent>()).data[0] as c_ulong }
}
pub fn ev_time(e: &XEvent) -> c_ulong {
    unsafe { (*(e as *const XEvent).cast::<XButtonOrMotionEvent>()).time }
}

const RTLD_LAZY: c_int = 1;
const XLIB: &[u8] = b"libX11.so.6\0";

unsafe extern "C" {
    fn dlopen(filename: *const c_char, flags: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
    pub fn pipe2(fds: *mut c_int, flags: c_int) -> c_int;
    pub fn read(fd: c_int, buf: *mut c_void, count: usize) -> isize;
    pub fn write(fd: c_int, buf: *const c_void, count: usize) -> isize;
    pub fn close(fd: c_int) -> c_int;
    pub fn poll(fds: *mut pollfd, nfds: c_ulong, timeout: c_int) -> c_int;
}

const SYMBOLS: &[&[u8]] = &[
    b"XOpenDisplay\0",        // 0
    b"XCloseDisplay\0",       // 1
    b"XDefaultScreen\0",      // 2
    b"XDefaultRootWindow\0",  // 3
    b"XConnectionNumber\0",   // 4
    b"XDisplayWidth\0",       // 5
    b"XDisplayHeight\0",      // 6
    b"XFlush\0",              // 7
    b"XPending\0",            // 8
    b"XNextEvent\0",          // 9
    b"XCreateSimpleWindow\0", // 10
    b"XSelectInput\0",        // 11
    b"XMapRaised\0",          // 12
    b"XUnmapWindow\0",        // 13
    b"XDestroyWindow\0",      // 14
    b"XMoveWindow\0",         // 15
    b"XResizeWindow\0",       // 16
    b"XStoreName\0",          // 17
    b"XInternAtom\0",         // 18
    b"XChangeProperty\0",     // 19
    b"XSetWMProtocols\0",     // 20
    b"XSendEvent\0",          // 21
    b"XCreateGC\0",           // 22
    b"XFreeGC\0",             // 23
    b"XDefaultVisual\0",      // 24
    b"XDefaultDepth\0",       // 25
    b"XCreateImage\0",        // 26
    b"XPutImage\0",           // 27
    b"XDestroyImage\0",       // 28
    b"XLookupKeysym\0",       // 29
    b"XLookupString\0",       // 30
    b"XCreateFontCursor\0",   // 31
    b"XDefineCursor\0",       // 32
    b"XGrabPointer\0",        // 33
    b"XUngrabPointer\0",      // 34
    b"XFreeCursor\0",         // 35
    b"XMoveResizeWindow\0",   // 36
];

const XL: usize = SYMBOLS.len();
static mut PTRS: [*mut c_void; XL] = [core::ptr::null_mut(); XL];
static STATE: AtomicI8 = AtomicI8::new(0);

pub fn available() -> bool {
    ensure_loaded();
    STATE.load(Ordering::Acquire) == 1
}

fn ensure_loaded() {
    let st = STATE.load(Ordering::Acquire);
    if st == 1 || st == -1 {
        return;
    }
    if STATE
        .compare_exchange(0, 2, Ordering::AcqRel, Ordering::Acquire)
        .is_err()
    {
        while STATE.load(Ordering::Acquire) == 2 {
            core::hint::spin_loop();
        }
        return;
    }
    let ok = unsafe {
        let handle = dlopen(XLIB.as_ptr().cast(), RTLD_LAZY);
        if handle.is_null() {
            false
        } else {
            let mut all_ok = true;
            for (i, name) in SYMBOLS.iter().enumerate() {
                let p = dlsym(handle, name.as_ptr().cast());
                if p.is_null() {
                    all_ok = false;
                    break;
                }
                PTRS[i] = p;
            }
            all_ok
        }
    };
    STATE.store(if ok { 1 } else { -1 }, Ordering::Release);
}

fn sym(i: usize) -> *mut c_void {
    ensure_loaded();
    if STATE.load(Ordering::Acquire) != 1 {
        return core::ptr::null_mut();
    }
    unsafe { PTRS[i] }
}

macro_rules! xfn {
    ($idx:expr, $name:ident ( $($a:ident : $t:ty),* $(,)? ) -> $r:ty) => {
        #[allow(clippy::too_many_arguments)]
        pub unsafe fn $name($($a: $t),*) -> $r {
            const _: () = assert!($idx < XL);
            let p = sym($idx);
            if p.is_null() {
                return unsafe { core::mem::zeroed::<$r>() };
            }
            unsafe {
                let f: unsafe extern "C" fn($($t),*) -> $r =
                    core::mem::transmute::<*mut c_void, unsafe extern "C" fn($($t),*) -> $r>(p);
                f($($a),*)
            }
        }
    };
}

xfn!(0, XOpenDisplay(name: *const c_char) -> *mut Display);
xfn!(1, XCloseDisplay(display: *mut Display) -> c_int);
xfn!(2, XDefaultScreen(display: *mut Display) -> c_int);
xfn!(3, XDefaultRootWindow(display: *mut Display) -> Window);
xfn!(4, XConnectionNumber(display: *mut Display) -> c_int);
xfn!(
    5,
    XDisplayWidth(display: *mut Display, screen: c_int) -> c_int
);
xfn!(
    6,
    XDisplayHeight(display: *mut Display, screen: c_int) -> c_int
);
xfn!(7, XFlush(display: *mut Display) -> c_int);
xfn!(8, XPending(display: *mut Display) -> c_int);
xfn!(
    9,
    XNextEvent(display: *mut Display, event: *mut XEvent) -> c_int
);
xfn!(
    10,
    XCreateSimpleWindow(
        display: *mut Display,
        parent: Window,
        x: c_int,
        y: c_int,
        w: c_uint,
        h: c_uint,
        bw: c_uint,
        border: c_ulong,
        bg: c_ulong,
    ) -> Window
);
xfn!(
    11,
    XSelectInput(display: *mut Display, w: Window, mask: c_long) -> c_int
);
xfn!(12, XMapRaised(display: *mut Display, w: Window) -> c_int);
xfn!(13, XUnmapWindow(display: *mut Display, w: Window) -> c_int);
xfn!(
    14,
    XDestroyWindow(display: *mut Display, w: Window) -> c_int
);
xfn!(
    15,
    XMoveWindow(display: *mut Display, w: Window, x: c_int, y: c_int) -> c_int
);
xfn!(
    16,
    XResizeWindow(display: *mut Display, w: Window, w_px: c_uint, h_px: c_uint) -> c_int
);
xfn!(
    17,
    XStoreName(display: *mut Display, w: Window, name: *const c_char) -> c_int
);
xfn!(
    18,
    XInternAtom(display: *mut Display, name: *const c_char, only_if_exists: Bool) -> Atom
);
xfn!(
    19,
    XChangeProperty(
        display: *mut Display,
        w: Window,
        prop: Atom,
        ty: Atom,
        fmt: c_int,
        mode: c_int,
        data: *const u8,
        nelems: c_int,
    ) -> c_int
);
xfn!(
    20,
    XSetWMProtocols(display: *mut Display, w: Window, prots: *mut Atom, count: c_int) -> Status
);
xfn!(
    21,
    XSendEvent(
        display: *mut Display,
        w: Window,
        prop: Bool,
        mask: c_long,
        ev: *mut XEvent,
    ) -> Status
);
xfn!(
    22,
    XCreateGC(display: *mut Display, d: Drawable, mask: c_ulong, values: *mut c_void) -> GC
);
xfn!(23, XFreeGC(display: *mut Display, gc: GC) -> c_int);
xfn!(
    24,
    XDefaultVisual(display: *mut Display, screen: c_int) -> *mut Visual
);
xfn!(
    25,
    XDefaultDepth(display: *mut Display, screen: c_int) -> c_int
);
xfn!(
    26,
    XCreateImage(
        display: *mut Display,
        visual: *mut Visual,
        depth: c_uint,
        fmt: c_int,
        offset: c_int,
        data: *mut c_char,
        w: c_uint,
        h: c_uint,
        pad: c_int,
        bpl: c_int,
    ) -> *mut c_void
);
xfn!(
    27,
    XPutImage(
        display: *mut Display,
        d: Drawable,
        gc: GC,
        img: *mut c_void,
        sx: c_int,
        sy: c_int,
        dx: c_int,
        dy: c_int,
        w: c_uint,
        h: c_uint,
    ) -> c_int
);
xfn!(28, XDestroyImage(img: *mut c_void) -> c_int);
xfn!(29, XLookupKeysym(ev: *mut XEvent, index: c_int) -> KeySym);
xfn!(
    30,
    XLookupString(
        ev: *mut XEvent,
        buf: *mut c_char,
        bytes: c_int,
        keysym: *mut KeySym,
        status: *mut c_void,
    ) -> c_int
);
xfn!(
    31,
    XCreateFontCursor(display: *mut Display, shape: c_uint) -> Cursor
);
xfn!(
    32,
    XDefineCursor(display: *mut Display, w: Window, cursor: Cursor) -> c_int
);
xfn!(
    33,
    XGrabPointer(
        display: *mut Display,
        grab_w: Window,
        owner: Bool,
        mask: c_uint,
        pmode: c_int,
        kmode: c_int,
        confine: Window,
        cursor: Cursor,
        time: c_ulong,
    ) -> c_int
);
xfn!(
    34,
    XUngrabPointer(display: *mut Display, time: c_ulong) -> c_int
);
xfn!(
    35,
    XFreeCursor(display: *mut Display, cursor: Cursor) -> c_int
);
xfn!(
    36,
    XMoveResizeWindow(
        display: *mut Display,
        w: Window,
        x: c_int,
        y: c_int,
        width: c_uint,
        height: c_uint,
    ) -> c_int
);

pub fn set_client_message(e: &mut XEvent, window: Window, msg_type: Atom, data: &[c_long; 5]) {
    unsafe {
        let cm = &mut *(e as *mut XEvent).cast::<XClientMessageEvent>();
        cm.type_ = ClientMessage;
        cm.window = window;
        cm.message_type = msg_type;
        cm.format = 32;
        cm.data = *data;
    }
}

pub unsafe fn malloc_buf(bytes: usize) -> *mut u8 {
    unsafe extern "C" {
        fn malloc(size: usize) -> *mut c_void;
    }
    unsafe { malloc(bytes).cast::<u8>() }
}

pub unsafe fn free_buf(ptr: *mut u8) {
    unsafe extern "C" {
        fn free(ptr: *mut c_void);
    }
    if !ptr.is_null() {
        unsafe { free(ptr.cast::<c_void>()) };
    }
}
