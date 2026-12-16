// In-process KeyHistory recorder, WH_KEYBOARD_LL/WH_MOUSE_LL + RegisterHotKey
// proxy/virtualizer, live hook toggle/reclaim, and synthetic key dispatcher.

#include "key_tracker.h"
#include "trampoline.h"
#include "inspector.h"
#include "../common/encoding.h"

#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace key_tracker {

namespace {

constexpr size_t kRingCapacity = 4096;
// KBDLLHOOKSTRUCT / MSLLHOOKSTRUCT low-level hook flags for synthetic input.
constexpr DWORD kFlagKbdSynthetic = 0x10;
constexpr DWORD kFlagMouseSynthetic = 0x01;

enum EventKind : uint32_t {
    kKeyDown = 1,
    kKeyUp = 2,
    kMouseDown = 3,
    kMouseUp = 4,
    kHotKeyTrigger = 5,
    kSyntheticSend = 6,
    kPostKey = 7,
    kHookInstall = 8,
    kHookRemove = 9,
    kHotKeyRegister = 10,
    kHotKeyUnregister = 11,
    kConflict = 12,
    kDebuggerDispatch = 13,
};

struct KeyEvent {
    uint64_t seq;
    uint64_t qpc;
    uint32_t kind;
    uint32_t vk;
    uint32_t sc;
    uint32_t modifiers;
    DWORD flags;
    DWORD tid;
    int32_t hk_id;
    int32_t os_error;
    bool synthetic;
    bool blocked;
    bool ignored;
    char key_name[32];
    char source[32];
    char detail[96];
};

struct TrackedHook {
    HHOOK reported_handle = nullptr; // handle returned to AHK
    HHOOK os_handle = nullptr;       // actual Win32 HHOOK (nullptr when virtualized/blocked)
    int id_hook = 0;
    HOOKPROC orig_lpfn = nullptr;
    HINSTANCE orig_hmod = nullptr;
    DWORD tid = 0;       // dwThreadId passed to SetWindowsHookEx
    DWORD owner_tid = 0; // GetCurrentThreadId() of caller thread
    bool active = false;
    bool blocked = false;
    uint64_t install_seq = 0;
};

struct TrackedHotKey {
    HWND hwnd = nullptr;
    int id = 0;
    UINT mods = 0;
    UINT vk = 0;
    bool active = false;
    bool blocked = false;
    bool conflict = false;
    DWORD last_error = 0;
    char combo[48]{};
};

struct IatBackup {
    void **slot = nullptr;
    void *original = nullptr;
};

struct DeferredKeyResult {
    bool completed = false;
    json::Value payload;
};

CRITICAL_SECTION g_ring_cs;
bool g_ring_cs_init = false;
KeyEvent g_ring[kRingCapacity]{};
uint64_t g_next_seq = 1;
double g_qpc_freq_ms = 1000.0;

std::mutex g_state_mu;
std::vector<IatBackup> g_backups;
std::vector<hook::InlineHook> g_inline_hooks;
bool g_inline_installed = false;
std::vector<TrackedHook> g_hooks;
std::vector<TrackedHotKey> g_hotkeys;
uintptr_t g_synth_hook_seq = 1;
HMODULE g_agent_module = nullptr;
bool g_installed = false;
std::atomic<bool> g_block_hooks{false};
std::atomic<MainThreadRunnerFn> g_main_thread_runner{nullptr};

std::atomic<HOOKPROC> g_kb_orig_lpfn{nullptr};
std::atomic<HOOKPROC> g_mouse_orig_lpfn{nullptr};
std::atomic<HHOOK> g_kb_os_handle{nullptr};
std::atomic<HHOOK> g_mouse_os_handle{nullptr};
std::atomic<int> g_hook_inflight{0};
thread_local int tls_in_dispatcher = 0;
thread_local UINT tls_dispatch_mods_mask = 0;

std::mutex g_deferred_mu;
std::unordered_map<int64_t, DeferredKeyResult> g_deferred;

typedef HHOOK(WINAPI *SetWindowsHookExWFn)(int, HOOKPROC, HINSTANCE, DWORD);
typedef HHOOK(WINAPI *SetWindowsHookExAFn)(int, HOOKPROC, HINSTANCE, DWORD);
typedef BOOL(WINAPI *UnhookWindowsHookExFn)(HHOOK);
typedef BOOL(WINAPI *RegisterHotKeyFn)(HWND, int, UINT, UINT);
typedef BOOL(WINAPI *UnregisterHotKeyFn)(HWND, int);
typedef UINT(WINAPI *SendInputFn)(UINT, LPINPUT, int);
typedef VOID(WINAPI *KeybdEventFn)(BYTE, BYTE, DWORD, ULONG_PTR);
typedef VOID(WINAPI *MouseEventFn)(DWORD, DWORD, DWORD, DWORD, ULONG_PTR);
typedef BOOL(WINAPI *PostMessageWFn)(HWND, UINT, WPARAM, LPARAM);
typedef BOOL(WINAPI *PostMessageAFn)(HWND, UINT, WPARAM, LPARAM);
typedef SHORT(WINAPI *GetKeyStateFn)(int);
typedef SHORT(WINAPI *GetAsyncKeyStateFn)(int);

SetWindowsHookExWFn g_orig_SetWindowsHookExW = nullptr;
SetWindowsHookExAFn g_orig_SetWindowsHookExA = nullptr;
UnhookWindowsHookExFn g_orig_UnhookWindowsHookEx = nullptr;
RegisterHotKeyFn g_orig_RegisterHotKey = nullptr;
UnregisterHotKeyFn g_orig_UnregisterHotKey = nullptr;
SendInputFn g_orig_SendInput = nullptr;
KeybdEventFn g_orig_keybd_event = nullptr;
MouseEventFn g_orig_mouse_event = nullptr;
PostMessageWFn g_orig_PostMessageW = nullptr;
PostMessageAFn g_orig_PostMessageA = nullptr;
GetKeyStateFn g_orig_GetKeyState = nullptr;
GetAsyncKeyStateFn g_orig_GetAsyncKeyState = nullptr;

bool ModMaskMatchesVk(UINT mask, int vk)
{
    if ((mask & MOD_CONTROL) && (vk == VK_CONTROL || vk == VK_LCONTROL)) return true;
    if ((mask & MOD_SHIFT) && (vk == VK_SHIFT || vk == VK_LSHIFT)) return true;
    if ((mask & MOD_ALT) && (vk == VK_MENU || vk == VK_LMENU)) return true;
    if ((mask & MOD_WIN) && (vk == VK_LWIN)) return true;
    return false;
}

UINT VkToModBit(uint32_t mvk)
{
    if (mvk == VK_LCONTROL || mvk == VK_CONTROL) return MOD_CONTROL;
    if (mvk == VK_LSHIFT || mvk == VK_SHIFT) return MOD_SHIFT;
    if (mvk == VK_LMENU || mvk == VK_MENU) return MOD_ALT;
    if (mvk == VK_LWIN) return MOD_WIN;
    return 0;
}

SHORT WINAPI Hook_GetKeyState(int nVirtKey)
{
    UINT m = tls_dispatch_mods_mask;
    if (m != 0 && ModMaskMatchesVk(m, nVirtKey))
        return static_cast<SHORT>(-32768);
    return g_orig_GetKeyState ? g_orig_GetKeyState(nVirtKey) : 0;
}

SHORT WINAPI Hook_GetAsyncKeyState(int vKey)
{
    UINT m = tls_dispatch_mods_mask;
    if (m != 0 && ModMaskMatchesVk(m, vKey))
        return static_cast<SHORT>(-32768);
    return g_orig_GetAsyncKeyState ? g_orig_GetAsyncKeyState(vKey) : 0;
}

uint64_t QpcNow()
{
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return (uint64_t)li.QuadPart;
}

void CopyCStr(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

const char *KindToStr(uint32_t kind)
{
    switch (kind)
    {
    case kKeyDown: return "key_down";
    case kKeyUp: return "key_up";
    case kMouseDown: return "mouse_down";
    case kMouseUp: return "mouse_up";
    case kHotKeyTrigger: return "hotkey_trigger";
    case kSyntheticSend: return "synthetic_send";
    case kPostKey: return "post_key";
    case kHookInstall: return "hook_install";
    case kHookRemove: return "hook_remove";
    case kHotKeyRegister: return "hotkey_register";
    case kHotKeyUnregister: return "hotkey_unregister";
    case kConflict: return "conflict";
    case kDebuggerDispatch: return "debugger_dispatch";
    default: return "unknown";
    }
}

void ResolveKeyName(uint32_t vk, uint32_t sc, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    switch (vk)
    {
    case 0: CopyCStr(out, cap, sc ? "ScanKey" : ""); return;
    case VK_LBUTTON: CopyCStr(out, cap, "LButton"); return;
    case VK_RBUTTON: CopyCStr(out, cap, "RButton"); return;
    case VK_MBUTTON: CopyCStr(out, cap, "MButton"); return;
    case VK_XBUTTON1: CopyCStr(out, cap, "XButton1"); return;
    case VK_XBUTTON2: CopyCStr(out, cap, "XButton2"); return;
    case VK_BACK: CopyCStr(out, cap, "Backspace"); return;
    case VK_TAB: CopyCStr(out, cap, "Tab"); return;
    case VK_RETURN: CopyCStr(out, cap, "Enter"); return;
    case VK_SHIFT: CopyCStr(out, cap, "Shift"); return;
    case VK_CONTROL: CopyCStr(out, cap, "Ctrl"); return;
    case VK_MENU: CopyCStr(out, cap, "Alt"); return;
    case VK_PAUSE: CopyCStr(out, cap, "Pause"); return;
    case VK_CAPITAL: CopyCStr(out, cap, "CapsLock"); return;
    case VK_ESCAPE: CopyCStr(out, cap, "Escape"); return;
    case VK_SPACE: CopyCStr(out, cap, "Space"); return;
    case VK_PRIOR: CopyCStr(out, cap, "PgUp"); return;
    case VK_NEXT: CopyCStr(out, cap, "PgDn"); return;
    case VK_END: CopyCStr(out, cap, "End"); return;
    case VK_HOME: CopyCStr(out, cap, "Home"); return;
    case VK_LEFT: CopyCStr(out, cap, "Left"); return;
    case VK_UP: CopyCStr(out, cap, "Up"); return;
    case VK_RIGHT: CopyCStr(out, cap, "Right"); return;
    case VK_DOWN: CopyCStr(out, cap, "Down"); return;
    case VK_SNAPSHOT: CopyCStr(out, cap, "PrintScreen"); return;
    case VK_INSERT: CopyCStr(out, cap, "Insert"); return;
    case VK_DELETE: CopyCStr(out, cap, "Delete"); return;
    case VK_LWIN: CopyCStr(out, cap, "LWin"); return;
    case VK_RWIN: CopyCStr(out, cap, "RWin"); return;
    case VK_APPS: CopyCStr(out, cap, "AppsKey"); return;
    case VK_LSHIFT: CopyCStr(out, cap, "LShift"); return;
    case VK_RSHIFT: CopyCStr(out, cap, "RShift"); return;
    case VK_LCONTROL: CopyCStr(out, cap, "LCtrl"); return;
    case VK_RCONTROL: CopyCStr(out, cap, "RCtrl"); return;
    case VK_LMENU: CopyCStr(out, cap, "LAlt"); return;
    case VK_RMENU: CopyCStr(out, cap, "RAlt"); return;
    case VK_NUMLOCK: CopyCStr(out, cap, "NumLock"); return;
    case VK_SCROLL: CopyCStr(out, cap, "ScrollLock"); return;
    default: break;
    }
    if (vk >= VK_F1 && vk <= VK_F24)
    {
        snprintf(out, cap, "F%u", (unsigned)(vk - VK_F1 + 1));
        return;
    }
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z'))
    {
        snprintf(out, cap, "%c", (char)vk);
        return;
    }
    UINT scan = sc ? sc : MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    LONG lp = (LONG)((scan & 0xFFu) << 16);
    wchar_t wbuf[32]{};
    if (scan != 0 && GetKeyNameTextW(lp, wbuf, _countof(wbuf)) > 0)
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, out, (int)cap, nullptr, nullptr);
        if (n > 1)
            return;
    }
    snprintf(out, cap, "vk%02X", (unsigned)vk);
}

void FormatCombo(UINT mods, UINT vk, char *out, size_t cap)
{
    char key_buf[32]{};
    ResolveKeyName(vk, 0, key_buf, sizeof(key_buf));
    std::string s;
    if (mods & MOD_CONTROL) s += "^";
    if (mods & MOD_ALT) s += "!";
    if (mods & MOD_SHIFT) s += "+";
    if (mods & MOD_WIN) s += "#";
    s += key_buf;
    CopyCStr(out, cap, s.c_str());
}

uint64_t PushEvent(uint32_t kind, uint32_t vk, uint32_t sc, uint32_t mods, DWORD flags,
                   int32_t hk_id, int32_t os_err, bool synthetic, bool blocked, bool ignored,
                   const char *key_override, const char *source, const char *detail)
{
    if (!g_ring_cs_init)
        return 0;
    KeyEvent ev{};
    ev.qpc = QpcNow();
    ev.kind = kind;
    ev.vk = vk;
    ev.sc = sc;
    ev.modifiers = mods;
    ev.flags = flags;
    ev.tid = GetCurrentThreadId();
    ev.hk_id = hk_id;
    ev.os_error = os_err;
    ev.synthetic = synthetic;
    ev.blocked = blocked;
    ev.ignored = ignored;
    if (key_override && *key_override)
        CopyCStr(ev.key_name, sizeof(ev.key_name), key_override);
    else
        ResolveKeyName(vk, sc, ev.key_name, sizeof(ev.key_name));
    CopyCStr(ev.source, sizeof(ev.source), source);
    CopyCStr(ev.detail, sizeof(ev.detail), detail);

    EnterCriticalSection(&g_ring_cs);
    uint64_t seq = g_next_seq++;
    ev.seq = seq;
    g_ring[seq % kRingCapacity] = ev;
    LeaveCriticalSection(&g_ring_cs);
    return seq;
}

LRESULT CALLBACK Proxy_LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    g_hook_inflight.fetch_add(1, std::memory_order_acq_rel);
    HOOKPROC orig = g_kb_orig_lpfn.load(std::memory_order_acquire);
    LRESULT res = orig ? orig(nCode, wParam, lParam) : CallNextHookEx(nullptr, nCode, wParam, lParam);
    if (nCode >= 0 && lParam && tls_in_dispatcher == 0)
    {
        const auto *kb = (const KBDLLHOOKSTRUCT *)lParam;
        bool is_up = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP || (kb->flags & LLKHF_UP) != 0);
        bool inj = (kb->flags & kFlagKbdSynthetic) != 0;
        bool swallowed = (res != 0);
        PushEvent(is_up ? kKeyUp : kKeyDown,
                  (uint32_t)kb->vkCode,
                  (uint32_t)kb->scanCode,
                  0,
                  kb->flags,
                  0,
                  0,
                  inj,
                  false,
                  swallowed,
                  nullptr,
                  "wh_keyboard_ll",
                  swallowed ? "consumed by AHK hook" : "passed");
    }
    g_hook_inflight.fetch_sub(1, std::memory_order_release);
    return res;
}

LRESULT CALLBACK Proxy_LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    g_hook_inflight.fetch_add(1, std::memory_order_acq_rel);
    HOOKPROC orig = g_mouse_orig_lpfn.load(std::memory_order_acquire);
    LRESULT res = orig ? orig(nCode, wParam, lParam) : CallNextHookEx(nullptr, nCode, wParam, lParam);
    if (nCode >= 0 && lParam && wParam != WM_MOUSEMOVE)
    {
        const auto *ms = (const MSLLHOOKSTRUCT *)lParam;
        uint32_t vk = 0;
        uint32_t kind = kMouseDown;
        const char *name = "Mouse";
        switch (wParam)
        {
        case WM_LBUTTONDOWN: vk = VK_LBUTTON; kind = kMouseDown; name = "LButton"; break;
        case WM_LBUTTONUP: vk = VK_LBUTTON; kind = kMouseUp; name = "LButton"; break;
        case WM_RBUTTONDOWN: vk = VK_RBUTTON; kind = kMouseDown; name = "RButton"; break;
        case WM_RBUTTONUP: vk = VK_RBUTTON; kind = kMouseUp; name = "RButton"; break;
        case WM_MBUTTONDOWN: vk = VK_MBUTTON; kind = kMouseDown; name = "MButton"; break;
        case WM_MBUTTONUP: vk = VK_MBUTTON; kind = kMouseUp; name = "MButton"; break;
        case WM_MOUSEWHEEL: kind = kMouseDown; name = ((short)HIWORD(ms->mouseData) >= 0) ? "WheelUp" : "WheelDown"; break;
        case WM_MOUSEHWHEEL: kind = kMouseDown; name = ((short)HIWORD(ms->mouseData) >= 0) ? "WheelRight" : "WheelLeft"; break;
        case WM_XBUTTONDOWN: vk = (HIWORD(ms->mouseData) == 1) ? VK_XBUTTON1 : VK_XBUTTON2; kind = kMouseDown; name = (vk == VK_XBUTTON1) ? "XButton1" : "XButton2"; break;
        case WM_XBUTTONUP: vk = (HIWORD(ms->mouseData) == 1) ? VK_XBUTTON1 : VK_XBUTTON2; kind = kMouseUp; name = (vk == VK_XBUTTON1) ? "XButton1" : "XButton2"; break;
        default: break;
        }
        bool inj = (ms->flags & kFlagMouseSynthetic) != 0;
        bool swallowed = (res != 0);
        PushEvent(kind, vk, 0, 0, ms->flags, 0, 0, inj, false, swallowed,
                  name, "wh_mouse_ll", swallowed ? "consumed by AHK hook" : "passed");
    }
    g_hook_inflight.fetch_sub(1, std::memory_order_release);
    return res;
}

HHOOK InstallHookImpl(bool is_wide, int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD tid)
{
    SetWindowsHookExWFn orig_fn = is_wide ? g_orig_SetWindowsHookExW
                                          : (SetWindowsHookExWFn)g_orig_SetWindowsHookExA;
    if (idHook != WH_KEYBOARD_LL && idHook != WH_MOUSE_LL)
        return orig_fn ? orig_fn(idHook, lpfn, hmod, tid) : nullptr;

    DWORD caller_tid = GetCurrentThreadId();
    const char *hname = (idHook == WH_KEYBOARD_LL) ? "WH_KEYBOARD_LL" : "WH_MOUSE_LL";
    if (g_block_hooks.load(std::memory_order_acquire))
    {
        HHOOK synth = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_state_mu);
            synth = (HHOOK)(uintptr_t)(0x484B0000ULL + g_synth_hook_seq++);
            TrackedHook th;
            th.reported_handle = synth;
            th.os_handle = nullptr;
            th.id_hook = idHook;
            th.orig_lpfn = lpfn;
            th.orig_hmod = hmod;
            th.tid = tid;
            th.owner_tid = caller_tid;
            th.active = true;
            th.blocked = true;
            g_hooks.push_back(th);
        }
        if (idHook == WH_KEYBOARD_LL)
            g_kb_orig_lpfn.store(lpfn, std::memory_order_release);
        else
            g_mouse_orig_lpfn.store(lpfn, std::memory_order_release);
        uint64_t seq = PushEvent(kHookInstall, 0, 0, (uint32_t)idHook, 0, 0, 0,
                                 false, true, false, hname, "set_windows_hook",
                                 "virtualized (block_hooks=true)");
        std::lock_guard<std::mutex> lock(g_state_mu);
        for (auto &h : g_hooks)
            if (h.reported_handle == synth) h.install_seq = seq;
        SetLastError(0);
        return synth;
    }

    if (idHook == WH_KEYBOARD_LL)
        g_kb_orig_lpfn.store(lpfn, std::memory_order_release);
    else
        g_mouse_orig_lpfn.store(lpfn, std::memory_order_release);

    HOOKPROC proxy = (idHook == WH_KEYBOARD_LL) ? Proxy_LowLevelKeyboardProc : Proxy_LowLevelMouseProc;
    HINSTANCE proxy_mod = g_agent_module ? g_agent_module : hmod;
    HHOOK ret = orig_fn ? orig_fn(idHook, proxy, proxy_mod, tid) : nullptr;
    DWORD gle = GetLastError();
    if (ret)
    {
        if (idHook == WH_KEYBOARD_LL)
            g_kb_os_handle.store(ret, std::memory_order_release);
        else
            g_mouse_os_handle.store(ret, std::memory_order_release);

        std::lock_guard<std::mutex> lock(g_state_mu);
        TrackedHook th;
        th.reported_handle = ret;
        th.os_handle = ret;
        th.id_hook = idHook;
        th.orig_lpfn = lpfn;
        th.orig_hmod = hmod;
        th.tid = tid;
        th.owner_tid = caller_tid;
        th.active = true;
        th.blocked = false;
        g_hooks.push_back(th);
    }
    uint64_t seq = PushEvent(kHookInstall, 0, 0, (uint32_t)idHook, 0, 0, (int32_t)gle,
                             false, false, ret == nullptr, hname, "set_windows_hook",
                             ret ? "installed via key_tracker proxy" : "SetWindowsHookEx failed");
    if (ret)
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        for (auto &h : g_hooks)
            if (h.reported_handle == ret) h.install_seq = seq;
    }
    SetLastError(gle);
    return ret;
}

HHOOK WINAPI Hook_SetWindowsHookExW(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD tid)
{
    return InstallHookImpl(true, idHook, lpfn, hmod, tid);
}

HHOOK WINAPI Hook_SetWindowsHookExA(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD tid)
{
    return InstallHookImpl(false, idHook, lpfn, hmod, tid);
}

BOOL WINAPI Hook_UnhookWindowsHookEx(HHOOK hhk)
{
    HHOOK real_to_unhook = hhk;
    int id_hook = 0;
    bool found = false;
    bool was_blocked = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        for (auto &h : g_hooks)
        {
            if (h.reported_handle == hhk && h.active)
            {
                found = true;
                id_hook = h.id_hook;
                was_blocked = h.blocked;
                real_to_unhook = h.os_handle;
                h.active = false;
                h.os_handle = nullptr;
                break;
            }
        }
        if (found)
        {
            HOOKPROC next_kb = nullptr, next_ms = nullptr;
            HHOOK next_kb_h = nullptr, next_ms_h = nullptr;
            for (auto it = g_hooks.rbegin(); it != g_hooks.rend(); ++it)
            {
                if (!it->active) continue;
                if (it->id_hook == WH_KEYBOARD_LL && !next_kb)
                {
                    next_kb = it->orig_lpfn;
                    next_kb_h = it->os_handle;
                }
                if (it->id_hook == WH_MOUSE_LL && !next_ms)
                {
                    next_ms = it->orig_lpfn;
                    next_ms_h = it->os_handle;
                }
            }
            if (id_hook == WH_KEYBOARD_LL)
            {
                g_kb_orig_lpfn.store(next_kb, std::memory_order_release);
                g_kb_os_handle.store(next_kb_h, std::memory_order_release);
            }
            if (id_hook == WH_MOUSE_LL)
            {
                g_mouse_orig_lpfn.store(next_ms, std::memory_order_release);
                g_mouse_os_handle.store(next_ms_h, std::memory_order_release);
            }
        }
    }

    if (found && was_blocked && !real_to_unhook)
    {
        const char *hname = (id_hook == WH_KEYBOARD_LL) ? "WH_KEYBOARD_LL" : "WH_MOUSE_LL";
        PushEvent(kHookRemove, 0, 0, (uint32_t)id_hook, 0, 0, 0, false, true, false,
                  hname, "unhook_windows_hook", "removed virtualized hook");
        SetLastError(0);
        return TRUE;
    }

    BOOL ret = (real_to_unhook && g_orig_UnhookWindowsHookEx)
                   ? g_orig_UnhookWindowsHookEx(real_to_unhook)
                   : (!found && g_orig_UnhookWindowsHookEx ? g_orig_UnhookWindowsHookEx(hhk) : TRUE);
    DWORD gle = GetLastError();
    if (found)
    {
        const char *hname = (id_hook == WH_KEYBOARD_LL) ? "WH_KEYBOARD_LL"
                            : (id_hook == WH_MOUSE_LL ? "WH_MOUSE_LL" : "Hook");
        PushEvent(kHookRemove, 0, 0, (uint32_t)id_hook, 0, 0, (int32_t)gle, false, false, false,
                  hname, "unhook_windows_hook", ret ? "unhooked" : "UnhookWindowsHookEx failed");
    }
    SetLastError(gle);
    return ret;
}

BOOL WINAPI Hook_RegisterHotKey(HWND hwnd, int id, UINT mod, UINT vk)
{
    char combo[48]{};
    FormatCombo(mod, vk, combo, sizeof(combo));

    if (g_block_hooks.load(std::memory_order_acquire))
    {
        bool conflict = false;
        {
            std::lock_guard<std::mutex> lock(g_state_mu);
            for (const auto &hk : g_hotkeys)
            {
                if (hk.active && hk.mods == mod && hk.vk == vk && (hk.hwnd != hwnd || hk.id != id))
                {
                    conflict = true;
                    break;
                }
            }
            TrackedHotKey entry;
            entry.hwnd = hwnd;
            entry.id = id;
            entry.mods = mod;
            entry.vk = vk;
            entry.active = !conflict;
            entry.blocked = true;
            entry.conflict = conflict;
            entry.last_error = conflict ? ERROR_HOTKEY_ALREADY_REGISTERED : 0;
            CopyCStr(entry.combo, sizeof(entry.combo), combo);

            bool replaced = false;
            for (auto &existing : g_hotkeys)
            {
                if (existing.hwnd == hwnd && existing.id == id)
                {
                    existing = entry;
                    replaced = true;
                    break;
                }
            }
            if (!replaced)
                g_hotkeys.push_back(entry);
        }
        if (conflict)
        {
            PushEvent(kConflict, vk, 0, mod, 0, (int32_t)id, ERROR_HOTKEY_ALREADY_REGISTERED,
                      false, true, true, combo, "register_hotkey",
                      "virtualized duplicate hotkey conflict");
            SetLastError(ERROR_HOTKEY_ALREADY_REGISTERED);
            return FALSE;
        }
        PushEvent(kHotKeyRegister, vk, 0, mod, 0, (int32_t)id, 0,
                  false, true, false, combo, "register_hotkey",
                  "virtualized (block_hooks=true)");
        SetLastError(0);
        return TRUE;
    }

    BOOL ret = g_orig_RegisterHotKey ? g_orig_RegisterHotKey(hwnd, id, mod, vk) : FALSE;
    DWORD gle = GetLastError();
    bool is_conflict = (!ret && gle == ERROR_HOTKEY_ALREADY_REGISTERED);
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        TrackedHotKey entry;
        entry.hwnd = hwnd;
        entry.id = id;
        entry.mods = mod;
        entry.vk = vk;
        entry.active = (ret != FALSE);
        entry.blocked = false;
        entry.conflict = is_conflict;
        entry.last_error = ret ? 0 : gle;
        CopyCStr(entry.combo, sizeof(entry.combo), combo);

        bool replaced = false;
        for (auto &existing : g_hotkeys)
        {
            if (existing.hwnd == hwnd && existing.id == id)
            {
                existing = entry;
                replaced = true;
                break;
            }
        }
        if (!replaced)
            g_hotkeys.push_back(entry);
    }

    if (is_conflict)
    {
        PushEvent(kConflict, vk, 0, mod, 0, (int32_t)id, (int32_t)gle,
                  false, false, true, combo, "register_hotkey",
                  "ERROR_HOTKEY_ALREADY_REGISTERED (owned by another hotkey/app)");
    }
    else
    {
        PushEvent(kHotKeyRegister, vk, 0, mod, 0, (int32_t)id, (int32_t)gle,
                  false, false, ret == FALSE, combo, "register_hotkey",
                  ret ? "registered" : "RegisterHotKey failed");
    }
    SetLastError(gle);
    return ret;
}

BOOL WINAPI Hook_UnregisterHotKey(HWND hwnd, int id)
{
    bool was_blocked = false;
    UINT mod = 0, vk = 0;
    char combo[48]{};
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        for (auto &hk : g_hotkeys)
        {
            if (hk.hwnd == hwnd && hk.id == id && hk.active)
            {
                was_blocked = hk.blocked;
                mod = hk.mods;
                vk = hk.vk;
                CopyCStr(combo, sizeof(combo), hk.combo);
                hk.active = false;
                break;
            }
        }
    }
    if (was_blocked)
    {
        PushEvent(kHotKeyUnregister, vk, 0, mod, 0, (int32_t)id, 0,
                  false, true, false, combo[0] ? combo : nullptr,
                  "unregister_hotkey", "unregistered virtualized hotkey");
        SetLastError(0);
        return TRUE;
    }
    BOOL ret = g_orig_UnregisterHotKey ? g_orig_UnregisterHotKey(hwnd, id) : FALSE;
    DWORD gle = GetLastError();
    if (vk || combo[0])
    {
        PushEvent(kHotKeyUnregister, vk, 0, mod, 0, (int32_t)id, (int32_t)gle,
                  false, false, ret == FALSE, combo[0] ? combo : nullptr,
                  "unregister_hotkey", ret ? "unregistered" : "UnregisterHotKey failed");
    }
    SetLastError(gle);
    return ret;
}

UINT WINAPI Hook_SendInput(UINT cInputs, LPINPUT pInputs, int cbSize)
{
    UINT ret = g_orig_SendInput ? g_orig_SendInput(cInputs, pInputs, cbSize) : 0;
    DWORD gle = GetLastError();
    if (pInputs && cInputs > 0)
    {
        UINT cap = std::min<UINT>(cInputs, 32u);
        for (UINT i = 0; i < cap; ++i)
        {
            const INPUT &in = pInputs[i];
            if (in.type == INPUT_KEYBOARD)
            {
                bool is_up = (in.ki.dwFlags & KEYEVENTF_KEYUP) != 0;
                PushEvent(is_up ? kKeyUp : kSyntheticSend,
                          (uint32_t)in.ki.wVk,
                          (uint32_t)in.ki.wScan,
                          0,
                          in.ki.dwFlags,
                          0,
                          (int32_t)gle,
                          true,
                          false,
                          ret == 0,
                          nullptr,
                          "sendinput",
                          is_up ? "SendInput KEYUP" : "SendInput KEYDOWN");
            }
            else if (in.type == INPUT_MOUSE)
            {
                DWORD mf = in.mi.dwFlags;
                const char *mname = nullptr;
                uint32_t kind = kSyntheticSend;
                if (mf & MOUSEEVENTF_LEFTDOWN) mname = "LButton";
                else if (mf & MOUSEEVENTF_LEFTUP) { mname = "LButton"; kind = kMouseUp; }
                else if (mf & MOUSEEVENTF_RIGHTDOWN) mname = "RButton";
                else if (mf & MOUSEEVENTF_RIGHTUP) { mname = "RButton"; kind = kMouseUp; }
                else if (mf & MOUSEEVENTF_MIDDLEDOWN) mname = "MButton";
                else if (mf & MOUSEEVENTF_MIDDLEUP) { mname = "MButton"; kind = kMouseUp; }
                else if (mf & MOUSEEVENTF_WHEEL) mname = "Wheel";
                if (mname)
                {
                    PushEvent(kind, 0, 0, 0, mf, 0, (int32_t)gle,
                              true, false, ret == 0, mname, "sendinput", "SendInput MOUSE");
                }
            }
        }
    }
    SetLastError(gle);
    return ret;
}

VOID WINAPI Hook_keybd_event(BYTE bVk, BYTE bScan, DWORD dwFlags, ULONG_PTR dwExtraInfo)
{
    if (g_orig_keybd_event)
        g_orig_keybd_event(bVk, bScan, dwFlags, dwExtraInfo);
    bool is_up = (dwFlags & KEYEVENTF_KEYUP) != 0;
    PushEvent(is_up ? kKeyUp : kSyntheticSend,
              (uint32_t)bVk, (uint32_t)bScan, 0, dwFlags, 0, 0,
              true, false, false, nullptr, "keybd_event",
              is_up ? "keybd_event UP" : "keybd_event DOWN");
}

VOID WINAPI Hook_mouse_event(DWORD dwFlags, DWORD dx, DWORD dy, DWORD dwData, ULONG_PTR dwExtraInfo)
{
    if (g_orig_mouse_event)
        g_orig_mouse_event(dwFlags, dx, dy, dwData, dwExtraInfo);
    if (dwFlags != MOUSEEVENTF_MOVE)
    {
        PushEvent(kSyntheticSend, 0, 0, 0, dwFlags, 0, 0,
                  true, false, false, "Mouse", "mouse_event", "mouse_event");
    }
}

void RecordPostMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, BOOL ret, DWORD gle, const char *src)
{
    (void)hwnd;
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP)
    {
        bool is_up = (msg == WM_KEYUP || msg == WM_SYSKEYUP);
        uint32_t sc = (uint32_t)((lp >> 16) & 0xFFu);
        PushEvent(is_up ? kKeyUp : kPostKey, (uint32_t)wp, sc, 0, (DWORD)lp,
                  0, (int32_t)gle, true, false, ret == FALSE,
                  nullptr, src, is_up ? "PostMessage KEYUP" : "PostMessage KEYDOWN");
    }
    else if (msg == WM_CHAR)
    {
        char ch_buf[16]{};
        if (wp >= 0x20 && wp < 0x7F)
            snprintf(ch_buf, sizeof(ch_buf), "'%c'", (char)wp);
        else
            snprintf(ch_buf, sizeof(ch_buf), "U+%04X", (unsigned)wp);
        PushEvent(kPostKey, 0, 0, 0, 0, 0, (int32_t)gle, true, false, ret == FALSE,
                  ch_buf, src, "PostMessage WM_CHAR");
    }
    else if (msg == WM_HOTKEY)
    {
        UINT mods = LOWORD(lp);
        UINT vk = HIWORD(lp);
        char combo[48]{};
        FormatCombo(mods, vk, combo, sizeof(combo));
        PushEvent(kHotKeyTrigger, vk, 0, mods, 0, (int32_t)wp, (int32_t)gle,
                  true, false, ret == FALSE, combo, src, "PostMessage WM_HOTKEY");
    }
}

BOOL WINAPI Hook_PostMessageW(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    BOOL ret = g_orig_PostMessageW ? g_orig_PostMessageW(hWnd, Msg, wParam, lParam) : FALSE;
    DWORD gle = GetLastError();
    if (tls_in_dispatcher == 0)
        RecordPostMsg(hWnd, Msg, wParam, lParam, ret, gle, "post_message");
    SetLastError(gle);
    return ret;
}

BOOL WINAPI Hook_PostMessageA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
    BOOL ret = g_orig_PostMessageA ? g_orig_PostMessageA(hWnd, Msg, wParam, lParam) : FALSE;
    DWORD gle = GetLastError();
    if (tls_in_dispatcher == 0)
        RecordPostMsg(hWnd, Msg, wParam, lParam, ret, gle, "post_message");
    SetLastError(gle);
    return ret;
}

bool PatchSlot(void **slot, void *hook_fn, void **orig_out)
{
    if (!slot || !hook_fn)
        return false;
    DWORD old_prot = 0;
    if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old_prot))
        return false;
    void *prev = *slot;
    if (prev != hook_fn)
    {
        if (orig_out && !*orig_out)
            *orig_out = prev;
        g_backups.push_back(IatBackup{slot, prev});
        *slot = hook_fn;
    }
    VirtualProtect(slot, sizeof(void *), old_prot, &old_prot);
    return true;
}

void PatchModuleIat(HMODULE mod)
{
    if (!mod)
        return;
    BYTE *base = (BYTE *)mod;
    auto *dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return;
    auto *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return;

    auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size)
        return;

    auto *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress);
    for (; imp->Name; ++imp)
    {
        const char *dll = (const char *)(base + imp->Name);
        if (_stricmp(dll, "user32.dll") != 0)
            continue;

        auto *oft = (IMAGE_THUNK_DATA *)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto *ft = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
        for (; oft->u1.AddressOfData; ++oft, ++ft)
        {
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal))
                continue;
            auto *by_name = (IMAGE_IMPORT_BY_NAME *)(base + oft->u1.AddressOfData);
            const char *fn = (const char *)by_name->Name;
            void **slot = (void **)&ft->u1.Function;

            if (strcmp(fn, "SetWindowsHookExW") == 0)
                PatchSlot(slot, (void *)&Hook_SetWindowsHookExW, (void **)&g_orig_SetWindowsHookExW);
            else if (strcmp(fn, "SetWindowsHookExA") == 0)
                PatchSlot(slot, (void *)&Hook_SetWindowsHookExA, (void **)&g_orig_SetWindowsHookExA);
            else if (strcmp(fn, "UnhookWindowsHookEx") == 0)
                PatchSlot(slot, (void *)&Hook_UnhookWindowsHookEx, (void **)&g_orig_UnhookWindowsHookEx);
            else if (strcmp(fn, "RegisterHotKey") == 0)
                PatchSlot(slot, (void *)&Hook_RegisterHotKey, (void **)&g_orig_RegisterHotKey);
            else if (strcmp(fn, "UnregisterHotKey") == 0)
                PatchSlot(slot, (void *)&Hook_UnregisterHotKey, (void **)&g_orig_UnregisterHotKey);
            else if (strcmp(fn, "SendInput") == 0)
                PatchSlot(slot, (void *)&Hook_SendInput, (void **)&g_orig_SendInput);
            else if (strcmp(fn, "keybd_event") == 0)
                PatchSlot(slot, (void *)&Hook_keybd_event, (void **)&g_orig_keybd_event);
            else if (strcmp(fn, "mouse_event") == 0)
                PatchSlot(slot, (void *)&Hook_mouse_event, (void **)&g_orig_mouse_event);
            else if (strcmp(fn, "PostMessageW") == 0)
                PatchSlot(slot, (void *)&Hook_PostMessageW, (void **)&g_orig_PostMessageW);
            else if (strcmp(fn, "PostMessageA") == 0)
                PatchSlot(slot, (void *)&Hook_PostMessageA, (void **)&g_orig_PostMessageA);
        }
    }
}

json::Value EventToJson(const KeyEvent &ev, uint64_t origin_qpc)
{
    json::Value o = json::Value::Object();
    o.Set("seq", json::Value::Int((int64_t)ev.seq));
    o.Set("kind", json::Value::String(KindToStr(ev.kind)));
    o.Set("vk", json::Value::Int((int64_t)ev.vk));
    o.Set("sc", json::Value::Int((int64_t)ev.sc));
    if (ev.modifiers != 0)
        o.Set("modifiers", json::Value::Int((int64_t)ev.modifiers));
    o.Set("key", json::Value::String(ev.key_name));
    o.Set("source", json::Value::String(ev.source));
    o.Set("synthetic", json::Value::Bool(ev.synthetic));
    o.Set("blocked", json::Value::Bool(ev.blocked));
    o.Set("ignored", json::Value::Bool(ev.ignored));
    o.Set("tid", json::Value::Int((int64_t)ev.tid));
    if (ev.hk_id != 0)
        o.Set("hotkeyId", json::Value::Int((int64_t)ev.hk_id));
    if (ev.os_error != 0)
        o.Set("osError", json::Value::Int((int64_t)ev.os_error));
    double ms = (g_qpc_freq_ms > 0.0) ? ((double)(ev.qpc - origin_qpc) / g_qpc_freq_ms) : 0.0;
    o.Set("elapsedMs", json::Value::Double(ms));
    if (ev.detail[0])
        o.Set("detail", json::Value::String(ev.detail));
    return o;
}

json::Value ToggleHooksOnMainThread(bool enable, bool reclaim_top)
{
    SetBlockHooks(!enable);
    SetWindowsHookExWFn swh = g_orig_SetWindowsHookExW ? g_orig_SetWindowsHookExW : &SetWindowsHookExW;
    UnhookWindowsHookExFn uwh = g_orig_UnhookWindowsHookEx ? g_orig_UnhookWindowsHookEx : &UnhookWindowsHookEx;
    RegisterHotKeyFn rhk = g_orig_RegisterHotKey ? g_orig_RegisterHotKey : &RegisterHotKey;
    UnregisterHotKeyFn urhk = g_orig_UnregisterHotKey ? g_orig_UnregisterHotKey : &UnregisterHotKey;

    std::vector<TrackedHook> hooks_snap;
    std::vector<TrackedHotKey> hotkeys_snap;
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        hooks_snap = g_hooks;
        hotkeys_snap = g_hotkeys;
    }

    int changed_hooks = 0;
    int changed_hotkeys = 0;
    int conflicts = 0;
    int errors = 0;

    // Perform Win32 hook / hotkey updates outside g_state_mu to avoid lock inversion
    for (auto &h : hooks_snap)
    {
        if (!h.active)
            continue;
        if (!enable)
        {
            if (h.os_handle)
            {
                uwh(h.os_handle);
                h.os_handle = nullptr;
                h.blocked = true;
                changed_hooks++;
                if (h.id_hook == WH_KEYBOARD_LL) g_kb_os_handle.store(nullptr, std::memory_order_release);
                if (h.id_hook == WH_MOUSE_LL) g_mouse_os_handle.store(nullptr, std::memory_order_release);
            }
        }
        else if (h.blocked || !h.os_handle || reclaim_top)
        {
            if (h.os_handle && reclaim_top)
            {
                uwh(h.os_handle);
                h.os_handle = nullptr;
            }
            HOOKPROC proxy = (h.id_hook == WH_KEYBOARD_LL) ? Proxy_LowLevelKeyboardProc : Proxy_LowLevelMouseProc;
            HINSTANCE proxy_mod = g_agent_module ? g_agent_module : h.orig_hmod;
            HHOOK nh = swh(h.id_hook, proxy, proxy_mod, h.tid);
            if (nh)
            {
                h.os_handle = nh;
                h.blocked = false;
                changed_hooks++;
                if (h.id_hook == WH_KEYBOARD_LL) g_kb_os_handle.store(nh, std::memory_order_release);
                if (h.id_hook == WH_MOUSE_LL) g_mouse_os_handle.store(nh, std::memory_order_release);
            }
            else
            {
                h.blocked = true;
                if (h.id_hook == WH_KEYBOARD_LL) g_kb_os_handle.store(nullptr, std::memory_order_release);
                if (h.id_hook == WH_MOUSE_LL) g_mouse_os_handle.store(nullptr, std::memory_order_release);
                errors++;
            }
        }
    }

    for (auto &hk : hotkeys_snap)
    {
        if (!hk.active)
            continue;
        if (!enable)
        {
            if (!hk.blocked)
            {
                urhk(hk.hwnd, hk.id);
                hk.blocked = true;
                changed_hotkeys++;
            }
        }
        else if (hk.blocked)
        {
            BOOL ok = rhk(hk.hwnd, hk.id, hk.mods, hk.vk);
            DWORD gle = GetLastError();
            if (ok)
            {
                hk.blocked = false;
                hk.conflict = false;
                hk.last_error = 0;
                changed_hotkeys++;
            }
            else
            {
                hk.last_error = gle;
                if (gle == ERROR_HOTKEY_ALREADY_REGISTERED)
                {
                    hk.conflict = true;
                    conflicts++;
                }
                else
                {
                    errors++;
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        for (const auto &hs : hooks_snap)
        {
            for (auto &dst : g_hooks)
            {
                if (dst.reported_handle == hs.reported_handle)
                {
                    dst.os_handle = hs.os_handle;
                    dst.blocked = hs.blocked;
                    break;
                }
            }
        }
        for (const auto &hks : hotkeys_snap)
        {
            for (auto &dst : g_hotkeys)
            {
                if (dst.hwnd == hks.hwnd && dst.id == hks.id)
                {
                    dst.blocked = hks.blocked;
                    dst.conflict = hks.conflict;
                    dst.last_error = hks.last_error;
                    break;
                }
            }
        }
    }

    const char *lbl = !enable ? "hooks_disabled" : (reclaim_top ? "hooks_reclaimed" : "hooks_enabled");
    PushEvent(enable ? kHookInstall : kHookRemove, 0, 0, 0, 0, 0, 0,
              false, !enable, errors > 0, lbl, "toggle_hooks",
              reclaim_top ? "reinstalled at top of LIFO hook chain" : lbl);

    json::Value hl = ListHooksJson();
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(errors == 0));
    out.Set("blockHooks", json::Value::Bool(!enable));
    out.Set("hooksEnabled", json::Value::Bool(enable));
    out.Set("reclaimed", json::Value::Bool(enable && reclaim_top));
    out.Set("hooksChanged", json::Value::Int(changed_hooks));
    out.Set("hotkeysChanged", json::Value::Int(changed_hotkeys));
    out.Set("conflicts", json::Value::Int(conflicts));
    if (errors > 0)
        out.Set("errors", json::Value::Int(errors));
    out.Set("hooks", hl.find("hooks") ? *hl.find("hooks") : json::Value::Array());
    return out;
}

bool IsExtendedVk(uint32_t vk)
{
    switch (vk)
    {
    case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END:
    case VK_PRIOR: case VK_NEXT: case VK_LEFT: case VK_RIGHT:
    case VK_UP: case VK_DOWN: case VK_RMENU: case VK_RCONTROL:
    case VK_LWIN: case VK_RWIN: case VK_APPS: case VK_SNAPSHOT:
    case VK_DIVIDE: case VK_NUMLOCK: case VK_CANCEL:
        return true;
    default:
        return false;
    }
}

bool ParseSingleKeyToken(const std::string &raw, uint32_t &out_vk)
{
    std::string k = enc::ToLowerAscii(enc::TrimAscii(raw));
    if (k.empty())
        return false;
    if (k == "enter" || k == "return") { out_vk = VK_RETURN; return true; }
    if (k == "esc" || k == "escape") { out_vk = VK_ESCAPE; return true; }
    if (k == "space") { out_vk = VK_SPACE; return true; }
    if (k == "tab") { out_vk = VK_TAB; return true; }
    if (k == "backspace" || k == "bs") { out_vk = VK_BACK; return true; }
    if (k == "delete" || k == "del") { out_vk = VK_DELETE; return true; }
    if (k == "insert" || k == "ins") { out_vk = VK_INSERT; return true; }
    if (k == "home") { out_vk = VK_HOME; return true; }
    if (k == "end") { out_vk = VK_END; return true; }
    if (k == "pgup" || k == "pageup") { out_vk = VK_PRIOR; return true; }
    if (k == "pgdn" || k == "pagedown") { out_vk = VK_NEXT; return true; }
    if (k == "left") { out_vk = VK_LEFT; return true; }
    if (k == "right") { out_vk = VK_RIGHT; return true; }
    if (k == "up") { out_vk = VK_UP; return true; }
    if (k == "down") { out_vk = VK_DOWN; return true; }
    if (k == "lwin") { out_vk = VK_LWIN; return true; }
    if (k == "rwin") { out_vk = VK_RWIN; return true; }
    if (k == "lctrl" || k == "ctrl") { out_vk = VK_LCONTROL; return true; }
    if (k == "rctrl") { out_vk = VK_RCONTROL; return true; }
    if (k == "lshift" || k == "shift") { out_vk = VK_LSHIFT; return true; }
    if (k == "rshift") { out_vk = VK_RSHIFT; return true; }
    if (k == "lalt" || k == "alt") { out_vk = VK_LMENU; return true; }
    if (k == "ralt") { out_vk = VK_RMENU; return true; }
    if (k == "capslock") { out_vk = VK_CAPITAL; return true; }
    if (k == "numlock") { out_vk = VK_NUMLOCK; return true; }
    if (k == "scrolllock") { out_vk = VK_SCROLL; return true; }
    if (k == "pause") { out_vk = VK_PAUSE; return true; }
    if (k == "printscreen") { out_vk = VK_SNAPSHOT; return true; }
    if (k == "appskey" || k == "apps") { out_vk = VK_APPS; return true; }
    if (k == "lbutton") { out_vk = VK_LBUTTON; return true; }
    if (k == "rbutton") { out_vk = VK_RBUTTON; return true; }
    if (k == "mbutton") { out_vk = VK_MBUTTON; return true; }
    if (k == "xbutton1") { out_vk = VK_XBUTTON1; return true; }
    if (k == "xbutton2") { out_vk = VK_XBUTTON2; return true; }
    if (k == "volume_mute") { out_vk = VK_VOLUME_MUTE; return true; }
    if (k == "volume_down") { out_vk = VK_VOLUME_DOWN; return true; }
    if (k == "volume_up") { out_vk = VK_VOLUME_UP; return true; }
    if (k == "media_next") { out_vk = VK_MEDIA_NEXT_TRACK; return true; }
    if (k == "media_prev") { out_vk = VK_MEDIA_PREV_TRACK; return true; }
    if (k == "media_stop") { out_vk = VK_MEDIA_STOP; return true; }
    if (k == "media_play_pause") { out_vk = VK_MEDIA_PLAY_PAUSE; return true; }
    if (k == "browser_back") { out_vk = VK_BROWSER_BACK; return true; }
    if (k == "browser_forward") { out_vk = VK_BROWSER_FORWARD; return true; }
    if (k == "browser_refresh") { out_vk = VK_BROWSER_REFRESH; return true; }
    if (k == "browser_home") { out_vk = VK_BROWSER_HOME; return true; }
    if (k == "numpadadd") { out_vk = VK_ADD; return true; }
    if (k == "numpadsub") { out_vk = VK_SUBTRACT; return true; }
    if (k == "numpadmult") { out_vk = VK_MULTIPLY; return true; }
    if (k == "numpaddiv") { out_vk = VK_DIVIDE; return true; }
    if (k == "numpaddot" || k == "numpaddel") { out_vk = VK_DECIMAL; return true; }
    if (k == "numpadenter") { out_vk = VK_RETURN; return true; }
    if (k.size() == 7 && k.rfind("numpad", 0) == 0 && k[6] >= '0' && k[6] <= '9')
    {
        out_vk = (uint32_t)(VK_NUMPAD0 + (k[6] - '0'));
        return true;
    }
    if (k[0] == 'f' && k.size() >= 2 && k.size() <= 3)
    {
        unsigned fn = (unsigned)strtoul(k.c_str() + 1, nullptr, 10);
        if (fn >= 1 && fn <= 24)
        {
            out_vk = (uint32_t)(VK_F1 + fn - 1);
            return true;
        }
    }
    if (k.rfind("vk", 0) == 0 && k.size() > 2)
    {
        out_vk = (uint32_t)strtoul(k.c_str() + 2, nullptr, 16);
        return out_vk != 0;
    }
    if (k.rfind("sc", 0) == 0 && k.size() > 2)
    {
        UINT sc_val = (UINT)strtoul(k.c_str() + 2, nullptr, 16);
        out_vk = (uint32_t)MapVirtualKeyW(sc_val, MAPVK_VSC_TO_VK_EX);
        return out_vk != 0;
    }
    if (k.rfind("0x", 0) == 0 && k.size() > 2)
    {
        out_vk = (uint32_t)strtoul(k.c_str() + 2, nullptr, 16);
        return out_vk != 0;
    }
    if (k.size() == 1)
    {
        unsigned char c = (unsigned char)k[0];
        if (c >= 'a' && c <= 'z') { out_vk = (uint32_t)(c - 'a' + 'A'); return true; }
        if (c >= '0' && c <= '9') { out_vk = (uint32_t)c; return true; }
        SHORT mapped = VkKeyScanA((char)c);
        if (mapped != -1)
        {
            out_vk = (uint32_t)(mapped & 0xFF);
            return true;
        }
    }
    return false;
}

bool ParseKeyAndModifiers(const std::string &key_spec, uint32_t vk_override,
                          const std::string &modifiers_spec, uint32_t &out_vk, UINT &out_mods)
{
    out_vk = vk_override;
    out_mods = 0;

    auto apply_mod_word = [&](const std::string &w) {
        std::string low = enc::ToLowerAscii(enc::TrimAscii(w));
        if (low == "ctrl" || low == "control" || low == "lctrl" || low == "rctrl") out_mods |= MOD_CONTROL;
        else if (low == "alt" || low == "lalt" || low == "ralt") out_mods |= MOD_ALT;
        else if (low == "shift" || low == "lshift" || low == "rshift") out_mods |= MOD_SHIFT;
        else if (low == "win" || low == "lwin" || low == "rwin") out_mods |= MOD_WIN;
    };

    if (!modifiers_spec.empty())
    {
        std::string tok;
        for (size_t i = 0; i < modifiers_spec.size(); ++i)
        {
            char ch = modifiers_spec[i];
            if (ch == ',' || ch == ' ')
            {
                apply_mod_word(tok);
                tok.clear();
            }
            else if (ch == '+')
            {
                if (!tok.empty())
                {
                    apply_mod_word(tok);
                    tok.clear();
                }
                else
                {
                    out_mods |= MOD_SHIFT; // AHK Shift symbol '+'
                }
            }
            else if (ch == '^') out_mods |= MOD_CONTROL;
            else if (ch == '!') out_mods |= MOD_ALT;
            else if (ch == '#') out_mods |= MOD_WIN;
            else tok.push_back(ch);
        }
        apply_mod_word(tok);
    }

    if (out_vk != 0)
        return true;

    std::string spec = enc::TrimAscii(key_spec);
    if (spec.empty())
        return false;

    // Leading AHK prefix characters (^ ! + #), stopping when remaining token is '+' itself
    while (spec.size() > 1)
    {
        char c = spec[0];
        if (c == '<' || c == '>')
        {
            if (spec.size() > 2 && (spec[1] == '^' || spec[1] == '!' || spec[1] == '+' || spec[1] == '#'))
            {
                spec.erase(spec.begin());
                continue;
            }
        }
        if (c == '^') { out_mods |= MOD_CONTROL; spec.erase(spec.begin()); }
        else if (c == '!') { out_mods |= MOD_ALT; spec.erase(spec.begin()); }
        else if (c == '+') { out_mods |= MOD_SHIFT; spec.erase(spec.begin()); }
        else if (c == '#') { out_mods |= MOD_WIN; spec.erase(spec.begin()); }
        else if (c == '*' || c == '$' || c == '~') { spec.erase(spec.begin()); }
        else break;
    }

    // Handle "Ctrl++" (ending in literal '+') as well as "Ctrl+Alt+K"
    if (spec.find('+') != std::string::npos && spec.size() > 1)
    {
        bool trailing_plus = (spec.size() >= 2 && spec[spec.size() - 1] == '+' && spec[spec.size() - 2] == '+');
        std::string core = trailing_plus ? spec.substr(0, spec.size() - 1) : spec;
        std::vector<std::string> parts;
        std::string cur;
        for (char c : core)
        {
            if (c == '+') { parts.push_back(cur); cur.clear(); }
            else cur.push_back(c);
        }
        if (!trailing_plus)
            parts.push_back(cur);
        else
            parts.push_back("+");
        for (size_t i = 0; i + 1 < parts.size(); ++i)
            apply_mod_word(parts[i]);
        return ParseSingleKeyToken(parts.back(), out_vk);
    }

    return ParseSingleKeyToken(spec, out_vk);
}

struct ScopedDispatchFlag {
    ScopedDispatchFlag() { ++tls_in_dispatcher; }
    ~ScopedDispatchFlag() { --tls_in_dispatcher; }
};

json::Value DispatchKeyOnMainThread(uint32_t vk, uint32_t sc, UINT mods,
                                  const std::string &event_mode,
                                  const std::string &source_mode)
{
    char combo[48]{};
    FormatCombo(mods, vk, combo, sizeof(combo));
    std::string smode = source_mode.empty() ? "auto" : enc::ToLowerAscii(enc::TrimAscii(source_mode));

    // 1. Check matching active RegisterHotKey unless caller explicitly requested ll_hook / post_message
    TrackedHotKey matched_hk{};
    bool has_hk = false;
    if (smode == "auto" || smode == "hotkey")
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        for (const auto &hk : g_hotkeys)
        {
            if (hk.active && hk.vk == vk && (hk.mods & 0x0Fu) == (mods & 0x0Fu))
            {
                matched_hk = hk;
                has_hk = true;
                break;
            }
        }
    }

    if (has_hk)
    {
        ScopedDispatchFlag guard;
        HWND target_hwnd = matched_hk.hwnd ? matched_hk.hwnd : inspector::FindMainWindow();
        PostMessageWFn pm = g_orig_PostMessageW ? g_orig_PostMessageW : &PostMessageW;
        BOOL posted = (target_hwnd && IsWindow(target_hwnd))
                          ? pm(target_hwnd, WM_HOTKEY, (WPARAM)matched_hk.id, MAKELPARAM(mods, vk))
                          : FALSE;
        uint64_t seq = PushEvent(kDebuggerDispatch, vk, sc, mods, 0, (int32_t)matched_hk.id,
                                 posted ? 0 : (int32_t)GetLastError(),
                                 true, matched_hk.blocked, !posted,
                                 combo, "debugger_dispatch", "dispatched WM_HOTKEY");
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(posted != FALSE));
        out.Set("method", json::Value::String("wm_hotkey"));
        out.Set("combo", json::Value::String(combo));
        out.Set("hotkeyId", json::Value::Int(matched_hk.id));
        out.Set("seq", json::Value::Int((int64_t)seq));
        return out;
    }

    // 2. Dispatch through active WH_KEYBOARD_LL callback (virtualized or live)
    HOOKPROC kb_proc = (smode == "auto" || smode == "ll_hook")
                           ? g_kb_orig_lpfn.load(std::memory_order_acquire)
                           : nullptr;
    if (kb_proc)
    {
        ScopedDispatchFlag guard;
        struct ScopedDispatchMods {
            ~ScopedDispatchMods() { tls_dispatch_mods_mask = 0; }
        } mods_guard;
        bool alt_down = (mods & MOD_ALT) != 0;
        auto fire_ll = [&](uint32_t key_vk, bool is_up) -> LRESULT {
            KBDLLHOOKSTRUCT ks{};
            ks.vkCode = key_vk;
            ks.scanCode = (key_vk == vk && sc) ? sc : MapVirtualKeyW(key_vk, MAPVK_VK_TO_VSC);
            DWORD fl = 0;
            if (is_up) fl |= LLKHF_UP;
            if (IsExtendedVk(key_vk)) fl |= LLKHF_EXTENDED;
            if (alt_down) fl |= LLKHF_ALTDOWN;
            ks.flags = fl;
            ks.time = GetTickCount();
            ks.dwExtraInfo = 0;
            UINT msg = alt_down ? (is_up ? WM_SYSKEYUP : WM_SYSKEYDOWN) : (is_up ? WM_KEYUP : WM_KEYDOWN);
            return kb_proc(HC_ACTION, msg, (LPARAM)&ks);
        };

        std::vector<uint32_t> held_mods;
        if (mods & MOD_CONTROL) held_mods.push_back(VK_LCONTROL);
        if (mods & MOD_ALT) held_mods.push_back(VK_LMENU);
        if (mods & MOD_SHIFT) held_mods.push_back(VK_LSHIFT);
        if (mods & MOD_WIN) held_mods.push_back(VK_LWIN);

        LRESULT lres = 0;
        if (event_mode == "down" || event_mode == "press")
        {
            for (uint32_t mvk : held_mods)
            {
                tls_dispatch_mods_mask |= VkToModBit(mvk);
                fire_ll(mvk, false);
            }
            lres = fire_ll(vk, false);
        }
        if (event_mode == "up" || event_mode == "press")
        {
            LRESULT up_res = fire_ll(vk, true);
            if (event_mode == "up")
                lres = up_res;
            for (auto it = held_mods.rbegin(); it != held_mods.rend(); ++it)
            {
                tls_dispatch_mods_mask &= ~VkToModBit(*it);
                fire_ll(*it, true);
            }
        }
        else if (event_mode == "down")
        {
            // Release synthetic modifiers so AHK does not keep Ctrl/Alt/Shift/Win logically stuck down
            for (auto it = held_mods.rbegin(); it != held_mods.rend(); ++it)
            {
                tls_dispatch_mods_mask &= ~VkToModBit(*it);
                fire_ll(*it, true);
            }
        }

        bool consumed = (lres != 0);
        uint64_t seq = PushEvent(kDebuggerDispatch, vk, sc, mods, 0, 0, 0,
                                 true, g_block_hooks.load(), consumed,
                                 combo, "debugger_dispatch",
                                 consumed ? "dispatched KBDLLHOOKSTRUCT (consumed by AHK)"
                                          : "dispatched KBDLLHOOKSTRUCT (passed)");
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("method", json::Value::String("wh_keyboard_ll"));
        out.Set("combo", json::Value::String(combo));
        out.Set("consumed", json::Value::Bool(consumed));
        out.Set("seq", json::Value::Int((int64_t)seq));
        return out;
    }

    // 3. Fallback: post WM_KEYDOWN/WM_KEYUP to AHK's main window
    HWND main_w = inspector::FindMainWindow();
    if (main_w && IsWindow(main_w))
    {
        ScopedDispatchFlag guard;
        PostMessageWFn pm = g_orig_PostMessageW ? g_orig_PostMessageW : &PostMessageW;
        DWORD ext_bit = IsExtendedVk(vk) ? (1u << 24) : 0u;
        if (event_mode == "down" || event_mode == "press")
            pm(main_w, WM_KEYDOWN, (WPARAM)vk, (LPARAM)(1u | (sc << 16) | ext_bit));
        if (event_mode == "up" || event_mode == "press")
            pm(main_w, WM_KEYUP, (WPARAM)vk, (LPARAM)(1u | (sc << 16) | ext_bit | 0xC0000000u));
        uint64_t seq = PushEvent(kDebuggerDispatch, vk, sc, mods, 0, 0, 0,
                                 true, false, false, combo, "debugger_dispatch",
                                 "posted WM_KEY* to main window");
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("method", json::Value::String("post_message"));
        out.Set("combo", json::Value::String(combo));
        out.Set("seq", json::Value::Int((int64_t)seq));
        return out;
    }

    json::Value err = json::Value::Object();
    err.Set("ok", json::Value::Bool(false));
    err.Set("error", json::Value::String("no active hotkey, keyboard hook, or target window to dispatch into"));
    return err;
}

struct ToggleTaskCtx {
    int64_t ticket = 0;
    bool enable = true;
    bool reclaim_top = false;
    json::Value result;
};

struct DispatchTaskCtx {
    int64_t ticket = 0;
    uint32_t vk = 0;
    uint32_t sc = 0;
    UINT mods = 0;
    std::string event_mode;
    std::string source_mode;
    json::Value result;
};

void InitRingBufferLocked(HMODULE agent_module, bool block_hooks)
{
    if (!g_ring_cs_init)
    {
        InitializeCriticalSectionAndSpinCount(&g_ring_cs, 2000);
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        g_qpc_freq_ms = freq.QuadPart ? ((double)freq.QuadPart / 1000.0) : 1000.0;
        g_ring_cs_init = true;
    }
    g_agent_module = agent_module;
    g_block_hooks.store(block_hooks, std::memory_order_release);
}

} // namespace

bool Install(HMODULE agent_module, bool block_hooks)
{
    std::lock_guard<std::mutex> lock(g_state_mu);
    InitRingBufferLocked(agent_module, block_hooks);
    if (g_installed)
        return true;

    PatchModuleIat(GetModuleHandleW(nullptr));

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE)
    {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me))
        {
            do
            {
                size_t mlen = wcslen(me.szModule);
                if (mlen >= 14 &&
                    _wcsnicmp(me.szModule, L"AutoHotkey", 10) == 0 &&
                    _wcsicmp(me.szModule + mlen - 4, L".dll") == 0)
                {
                    PatchModuleIat((HMODULE)me.modBaseAddr);
                }
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }

    g_installed = true;
    return true;
}

bool InstallInlineUser32Hooks(HMODULE agent_module, bool block_hooks)
{
    std::lock_guard<std::mutex> lock(g_state_mu);
    InitRingBufferLocked(agent_module, block_hooks);
    if (g_inline_installed)
    {
        g_installed = true;
        return true;
    }
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32)
        u32 = LoadLibraryW(L"user32.dll");
    if (!u32)
        return false;

    struct Entry { const char *name; void *detour; void **orig; };
    const Entry entries[] = {
        {"SetWindowsHookExW", (void *)&Hook_SetWindowsHookExW, (void **)&g_orig_SetWindowsHookExW},
        {"SetWindowsHookExA", (void *)&Hook_SetWindowsHookExA, (void **)&g_orig_SetWindowsHookExA},
        {"UnhookWindowsHookEx", (void *)&Hook_UnhookWindowsHookEx, (void **)&g_orig_UnhookWindowsHookEx},
        {"RegisterHotKey", (void *)&Hook_RegisterHotKey, (void **)&g_orig_RegisterHotKey},
        {"UnregisterHotKey", (void *)&Hook_UnregisterHotKey, (void **)&g_orig_UnregisterHotKey},
        {"SendInput", (void *)&Hook_SendInput, (void **)&g_orig_SendInput},
        {"keybd_event", (void *)&Hook_keybd_event, (void **)&g_orig_keybd_event},
        {"mouse_event", (void *)&Hook_mouse_event, (void **)&g_orig_mouse_event},
        {"GetKeyState", (void *)&Hook_GetKeyState, (void **)&g_orig_GetKeyState},
        {"GetAsyncKeyState", (void *)&Hook_GetAsyncKeyState, (void **)&g_orig_GetAsyncKeyState},
    };
    bool any = false;
    for (const auto &e : entries)
    {
        void *target = (void *)GetProcAddress(u32, e.name);
        if (!target)
            continue;
        hook::InlineHook h{};
        if (hook::Install(target, e.detour, e.orig, h))
        {
            g_inline_hooks.push_back(h);
            any = true;
        }
    }
    g_inline_installed = any;
    g_installed = any || g_installed;
    return any;
}

HHOOK CallOriginalSetWindowsHookExW(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD tid)
{
    SetWindowsHookExWFn fn = g_orig_SetWindowsHookExW ? g_orig_SetWindowsHookExW : &SetWindowsHookExW;
    return fn(idHook, lpfn, hmod, tid);
}

BOOL CallOriginalUnhookWindowsHookEx(HHOOK hhk)
{
    UnhookWindowsHookExFn fn = g_orig_UnhookWindowsHookEx ? g_orig_UnhookWindowsHookEx : &UnhookWindowsHookEx;
    return fn(hhk);
}

void RecordObservedKey(uint32_t vk, uint32_t sc, DWORD flags, bool is_down)
{
    if (!g_ring_cs_init)
        return;
    // When a proxied WH_KEYBOARD_LL hook is active, Proxy_LowLevelKeyboardProc already logs events.
    if (g_kb_os_handle.load(std::memory_order_acquire) != nullptr)
        return;
    bool synth = (flags & kFlagKbdSynthetic) != 0;
    PushEvent(is_down ? kKeyDown : kKeyUp, vk, sc, 0, flags, 0, 0,
              synth, false, false, nullptr, "ll_observer",
              is_down ? "observed key down" : "observed key up");
}

bool HasKeyboardHook()
{
    return g_kb_orig_lpfn.load(std::memory_order_acquire) != nullptr;
}

void SetMainThreadRunner(MainThreadRunnerFn runner)
{
    g_main_thread_runner.store(runner, std::memory_order_release);
}

void Uninstall(bool restore_orig_hooks)
{
    struct RestoreItem {
        int id_hook = 0;
        HOOKPROC lpfn = nullptr;
        HINSTANCE hmod = nullptr;
        DWORD tid = 0;
    };
    std::vector<HHOOK> to_unhook;
    std::vector<RestoreItem> to_restore;
    SetWindowsHookExWFn orig_swh = g_orig_SetWindowsHookExW;
    UnhookWindowsHookExFn orig_uwh = g_orig_UnhookWindowsHookEx;
    bool was_inline = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        if (!g_installed)
            return;

        for (auto &h : g_hooks)
        {
            if (h.active && h.os_handle)
            {
                to_unhook.push_back(h.os_handle);
                if (restore_orig_hooks && !h.blocked && h.orig_lpfn)
                    to_restore.push_back(RestoreItem{h.id_hook, h.orig_lpfn, h.orig_hmod, h.tid});
                h.os_handle = nullptr;
            }
            h.active = false;
        }
        g_kb_orig_lpfn.store(nullptr, std::memory_order_release);
        g_mouse_orig_lpfn.store(nullptr, std::memory_order_release);
        g_kb_os_handle.store(nullptr, std::memory_order_release);
        g_mouse_os_handle.store(nullptr, std::memory_order_release);
        g_main_thread_runner.store(nullptr, std::memory_order_release);

        for (auto it = g_backups.rbegin(); it != g_backups.rend(); ++it)
        {
            DWORD old_prot = 0;
            if (VirtualProtect(it->slot, sizeof(void *), PAGE_READWRITE, &old_prot))
            {
                *it->slot = it->original;
                VirtualProtect(it->slot, sizeof(void *), old_prot, &old_prot);
            }
        }
        g_backups.clear();
        was_inline = g_inline_installed;
        for (auto &ih : g_inline_hooks)
            hook::Remove(ih);
        g_inline_hooks.clear();
        g_inline_installed = false;
        g_hooks.clear();
        g_hotkeys.clear();
        g_installed = false;
        g_orig_SetWindowsHookExW = nullptr;
        g_orig_SetWindowsHookExA = nullptr;
        g_orig_UnhookWindowsHookEx = nullptr;
        g_orig_RegisterHotKey = nullptr;
        g_orig_UnregisterHotKey = nullptr;
        g_orig_SendInput = nullptr;
        g_orig_keybd_event = nullptr;
        g_orig_mouse_event = nullptr;
        g_orig_PostMessageW = nullptr;
        g_orig_PostMessageA = nullptr;
        g_orig_GetKeyState = nullptr;
        g_orig_GetAsyncKeyState = nullptr;
    }

    // After hook::Remove() freed inline trampolines, original APIs must be called directly.
    UnhookWindowsHookExFn uwh = (!was_inline && orig_uwh) ? orig_uwh : &UnhookWindowsHookEx;
    for (HHOOK h : to_unhook)
        uwh(h);
    if (restore_orig_hooks)
    {
        SetWindowsHookExWFn swh = (!was_inline && orig_swh) ? orig_swh : &SetWindowsHookExW;
        for (const auto &r : to_restore)
            swh(r.id_hook, r.lpfn, r.hmod, r.tid);
    }

    for (int w = 0; w < 50 && g_hook_inflight.load(std::memory_order_acquire) > 0; ++w)
        Sleep(5);

    if (!restore_orig_hooks && g_ring_cs_init)
    {
        DeleteCriticalSection(&g_ring_cs);
        g_ring_cs_init = false;
    }
}

void SetBlockHooks(bool block)
{
    g_block_hooks.store(block, std::memory_order_release);
}

bool GetBlockHooks()
{
    return g_block_hooks.load(std::memory_order_acquire);
}

bool HasActivity()
{
    if (!g_ring_cs_init)
        return false;
    EnterCriticalSection(&g_ring_cs);
    bool has = (g_next_seq > 1);
    LeaveCriticalSection(&g_ring_cs);
    if (has)
        return true;
    std::lock_guard<std::mutex> lock(g_state_mu);
    return !g_hooks.empty() || !g_hotkeys.empty();
}

void ClearHistory()
{
    if (!g_ring_cs_init)
        return;
    EnterCriticalSection(&g_ring_cs);
    g_next_seq = 1;
    memset(g_ring, 0, sizeof(g_ring));
    LeaveCriticalSection(&g_ring_cs);
}

json::Value ReadHistoryJson(uint64_t since_seq, size_t max_events,
                            const std::string &filter_key,
                            const std::string &filter_type)
{
    if (max_events == 0)
        max_events = 200;
    if (max_events > kRingCapacity)
        max_events = kRingCapacity;

    std::string fk = enc::ToLowerAscii(enc::TrimAscii(filter_key));
    std::string ft = enc::ToLowerAscii(enc::TrimAscii(filter_type));
    if (ft == "down")
        ft = "key_down";
    else if (ft == "up")
        ft = "key_up";

    std::vector<KeyEvent> snap;
    snap.reserve(kRingCapacity);
    uint64_t total_recorded = 0;
    uint64_t origin_qpc = 0;
    if (g_ring_cs_init)
    {
        EnterCriticalSection(&g_ring_cs);
        total_recorded = g_next_seq - 1;
        uint64_t first_seq = (total_recorded > kRingCapacity) ? (total_recorded - kRingCapacity + 1) : 1;
        uint64_t start_seq = std::max<uint64_t>(first_seq, since_seq ? since_seq : first_seq);
        if (total_recorded >= 1)
            origin_qpc = g_ring[first_seq % kRingCapacity].qpc;
        for (uint64_t s = start_seq; s <= total_recorded; ++s)
        {
            const KeyEvent &ev = g_ring[s % kRingCapacity];
            if (ev.seq == s)
                snap.push_back(ev);
        }
        LeaveCriticalSection(&g_ring_cs);
    }

    std::vector<json::Value> matched;
    for (const auto &ev : snap)
    {
        if (!fk.empty())
        {
            std::string kn = enc::ToLowerAscii(ev.key_name);
            if (kn.find(fk) == std::string::npos)
                continue;
        }
        if (!ft.empty())
        {
            std::string ks = KindToStr(ev.kind);
            if (ks != ft)
                continue;
        }
        matched.push_back(EventToJson(ev, origin_qpc));
    }

    size_t start_idx = (matched.size() > max_events) ? (matched.size() - max_events) : 0;
    json::Value arr = json::Value::Array();
    for (size_t i = start_idx; i < matched.size(); ++i)
        arr.Push(std::move(matched[i]));

    bool bh = g_block_hooks.load(std::memory_order_acquire);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("blockHooks", json::Value::Bool(bh));
    out.Set("hooksEnabled", json::Value::Bool(!bh));
    out.Set("totalEvents", json::Value::Int((int64_t)total_recorded));
    out.Set("returned", json::Value::Int((int64_t)arr.items.size()));
    out.Set("events", std::move(arr));
    return out;
}

json::Value ListHotkeysJson()
{
    json::Value hk_arr = json::Value::Array();
    json::Value conf_arr = json::Value::Array();

    std::lock_guard<std::mutex> lock(g_state_mu);
    for (size_t i = 0; i < g_hotkeys.size(); ++i)
    {
        const auto &hk = g_hotkeys[i];
        json::Value o = json::Value::Object();
        o.Set("id", json::Value::Int(hk.id));
        char hwbuf[32]{};
        snprintf(hwbuf, sizeof(hwbuf), "0x%llX", (unsigned long long)(uintptr_t)hk.hwnd);
        o.Set("hwnd", json::Value::String(hwbuf));
        o.Set("combo", json::Value::String(hk.combo));
        o.Set("vk", json::Value::Int((int64_t)hk.vk));
        o.Set("modifiers", json::Value::Int((int64_t)hk.mods));
        o.Set("active", json::Value::Bool(hk.active));
        o.Set("blocked", json::Value::Bool(hk.blocked));
        o.Set("conflict", json::Value::Bool(hk.conflict));
        if (hk.last_error != 0)
            o.Set("osError", json::Value::Int((int64_t)hk.last_error));
        hk_arr.Push(std::move(o));

        if (hk.conflict)
        {
            json::Value c = json::Value::Object();
            c.Set("type", json::Value::String("os_hotkey_conflict"));
            c.Set("combo", json::Value::String(hk.combo));
            c.Set("hotkeyId", json::Value::Int(hk.id));
            c.Set("osError", json::Value::Int((int64_t)hk.last_error));
            c.Set("detail", json::Value::String("RegisterHotKey collided (ERROR_HOTKEY_ALREADY_REGISTERED)"));
            conf_arr.Push(std::move(c));
        }
    }

    // Check internal hook-vs-RegisterHotKey overlap or global hook status
    bool has_kb_hook = g_kb_orig_lpfn.load(std::memory_order_acquire) != nullptr;
    if (has_kb_hook && !hk_arr.items.empty())
    {
        for (const auto &hk : g_hotkeys)
        {
            if (hk.active && hk.blocked && !g_hooks.empty())
            {
                json::Value c = json::Value::Object();
                c.Set("type", json::Value::String("virtualized_hotkey"));
                c.Set("combo", json::Value::String(hk.combo));
                c.Set("hotkeyId", json::Value::Int(hk.id));
                c.Set("detail", json::Value::String("Hotkey virtualized by block_hooks; invoke via key_history(action='dispatch') or toggle_hooks"));
                conf_arr.Push(std::move(c));
            }
        }
    }

    bool bh = g_block_hooks.load(std::memory_order_acquire);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("blockHooks", json::Value::Bool(bh));
    out.Set("hooksEnabled", json::Value::Bool(!bh));
    out.Set("hotkeys", std::move(hk_arr));
    out.Set("conflicts", std::move(conf_arr));
    return out;
}

json::Value ListHooksJson()
{
    json::Value arr = json::Value::Array();
    std::lock_guard<std::mutex> lock(g_state_mu);
    for (const auto &h : g_hooks)
    {
        json::Value o = json::Value::Object();
        char rbuf[32]{}, obuf[32]{};
        snprintf(rbuf, sizeof(rbuf), "0x%llX", (unsigned long long)(uintptr_t)h.reported_handle);
        snprintf(obuf, sizeof(obuf), "0x%llX", (unsigned long long)(uintptr_t)h.os_handle);
        o.Set("handle", json::Value::String(rbuf));
        o.Set("osHandle", json::Value::String(obuf));
        o.Set("idHook", json::Value::Int(h.id_hook));
        o.Set("hookType", json::Value::String(h.id_hook == WH_KEYBOARD_LL ? "WH_KEYBOARD_LL"
                                             : (h.id_hook == WH_MOUSE_LL ? "WH_MOUSE_LL" : "OTHER")));
        o.Set("tid", json::Value::Int((int64_t)(h.owner_tid ? h.owner_tid : h.tid)));
        o.Set("active", json::Value::Bool(h.active));
        o.Set("blocked", json::Value::Bool(h.blocked));
        o.Set("virtualized", json::Value::Bool(h.active && h.os_handle == nullptr));
        arr.Push(std::move(o));
    }
    bool bh = g_block_hooks.load(std::memory_order_acquire);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("blockHooks", json::Value::Bool(bh));
    out.Set("hooksEnabled", json::Value::Bool(!bh));
    out.Set("keyboardHookCallback", json::Value::Bool(g_kb_orig_lpfn.load() != nullptr));
    out.Set("mouseHookCallback", json::Value::Bool(g_mouse_orig_lpfn.load() != nullptr));
    out.Set("hooks", std::move(arr));
    return out;
}

json::Value ToggleHooks(bool enable, bool reclaim_top, bool defer)
{
    if (!defer)
    {
        struct SyncCtx {
            bool enable = true;
            bool reclaim_top = false;
            json::Value result;
        } ctx{enable, reclaim_top, json::Value::Null()};

        MainThreadRunnerFn runner = g_main_thread_runner.load(std::memory_order_acquire);
        auto fn = [](void *p) {
            auto *c = (SyncCtx *)p;
            c->result = ToggleHooksOnMainThread(c->enable, c->reclaim_top);
        };
        bool ran = runner ? runner(fn, &ctx, 3000) : inspector::RunOnMainThread(fn, &ctx, 3000);
        if (ran && !ctx.result.IsNull())
            return ctx.result;
        json::Value err = json::Value::Object();
        err.Set("ok", json::Value::Bool(false));
        err.Set("error", json::Value::String("main thread safepoint timed out for toggle_hooks"));
        return err;
    }

    int64_t ticket = inspector::AllocateSafepointTicket();
    auto *tctx = new ToggleTaskCtx();
    tctx->ticket = ticket;
    tctx->enable = enable;
    tctx->reclaim_top = reclaim_top;
    inspector::EnqueueAllocatedSafepoint(
        ticket,
        [](void *p) {
            auto *c = (ToggleTaskCtx *)p;
            json::Value r = ToggleHooksOnMainThread(c->enable, c->reclaim_top);
            std::lock_guard<std::mutex> lk(g_deferred_mu);
            g_deferred[c->ticket] = DeferredKeyResult{true, std::move(r)};
            delete c;
        },
        tctx);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("deferred", json::Value::Bool(true));
    out.Set("ticket", json::Value::Int(ticket));
    return out;
}

json::Value DispatchKey(const std::string &key_spec, uint32_t vk_override,
                      const std::string &modifiers_spec, const std::string &event_mode,
                      bool defer, const std::string &source_mode)
{
    uint32_t vk = 0;
    UINT mods = 0;
    if (!ParseKeyAndModifiers(key_spec, vk_override, modifiers_spec, vk, mods))
    {
        json::Value err = json::Value::Object();
        err.Set("ok", json::Value::Bool(false));
        err.Set("error", json::Value::String("could not parse key / vk: " + key_spec));
        return err;
    }

    std::string mode = enc::ToLowerAscii(enc::TrimAscii(event_mode));
    if (mode.empty())
        mode = "press";
    if (mode != "press" && mode != "down" && mode != "up")
    {
        json::Value err = json::Value::Object();
        err.Set("ok", json::Value::Bool(false));
        err.Set("error", json::Value::String("invalid event mode '" + mode + "': expected press | down | up"));
        return err;
    }
    uint32_t sc = (uint32_t)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);

    if (!defer)
    {
        struct SyncCtx {
            uint32_t vk = 0;
            uint32_t sc = 0;
            UINT mods = 0;
            std::string mode;
            std::string source_mode;
            json::Value result;
        } ctx{vk, sc, mods, mode, source_mode, json::Value::Null()};

        MainThreadRunnerFn runner = g_main_thread_runner.load(std::memory_order_acquire);
        auto fn = [](void *p) {
            auto *c = (SyncCtx *)p;
            c->result = DispatchKeyOnMainThread(c->vk, c->sc, c->mods, c->mode, c->source_mode);
        };
        bool ran = runner ? runner(fn, &ctx, 3000) : inspector::RunOnMainThread(fn, &ctx, 3000);
        if (ran && !ctx.result.IsNull())
            return ctx.result;
        json::Value err = json::Value::Object();
        err.Set("ok", json::Value::Bool(false));
        err.Set("error", json::Value::String("main thread safepoint timed out for dispatch"));
        return err;
    }

    int64_t ticket = inspector::AllocateSafepointTicket();
    auto *ictx = new DispatchTaskCtx();
    ictx->ticket = ticket;
    ictx->vk = vk;
    ictx->sc = sc;
    ictx->mods = mods;
    ictx->event_mode = mode;
    ictx->source_mode = source_mode;
    inspector::EnqueueAllocatedSafepoint(
        ticket,
        [](void *p) {
            auto *c = (DispatchTaskCtx *)p;
            json::Value r = DispatchKeyOnMainThread(c->vk, c->sc, c->mods, c->event_mode, c->source_mode);
            std::lock_guard<std::mutex> lk(g_deferred_mu);
            g_deferred[c->ticket] = DeferredKeyResult{true, std::move(r)};
            delete c;
        },
        ictx);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("deferred", json::Value::Bool(true));
    out.Set("ticket", json::Value::Int(ticket));
    return out;
}

bool CollectDeferred(int64_t ticket, json::Value &out_val)
{
    json::Value dummy;
    inspector::TryCollectDeferredSafepoint(ticket, dummy);
    std::lock_guard<std::mutex> lk(g_deferred_mu);
    auto it = g_deferred.find(ticket);
    if (it == g_deferred.end() || !it->second.completed)
        return false;
    out_val = std::move(it->second.payload);
    g_deferred.erase(it);
    return true;
}

} // namespace key_tracker
