// Synchronous Win32 dialog interception via PE IAT hooking.

#include "iat_shield.h"
#include "trampoline.h"

#include <commctrl.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace iat_shield {

namespace {

struct IatBackup {
    void **slot = nullptr;
    void *original = nullptr;
};

std::mutex g_mu;
std::mutex g_wnd_mu;
std::vector<IatBackup> g_backups;
std::vector<hook::InlineHook> g_inline_hooks;
bool g_inline_installed = false;
std::vector<TrackedWindow> g_tracked_windows;
std::unordered_map<HWND, std::wstring> g_cached_texts;
bool g_installed = false;
std::atomic<bool> g_suppress_all{true};
std::atomic<bool> g_render_gui{false};
thread_local int tls_in_render_override = 0;
DialogCallback g_cb = nullptr;
void *g_cb_ctx = nullptr;
ExitCallback g_exit_cb = nullptr;
void *g_exit_ctx = nullptr;

// Original function pointers
typedef void(WINAPI *ExitProcessFn)(UINT);
ExitProcessFn g_orig_ExitProcess = nullptr;
typedef void(__cdecl *CrtExitFn)(int);
CrtExitFn g_orig_CrtExit = nullptr;
CrtExitFn g_orig_CrtUnderscoreExit = nullptr;
typedef int(WINAPI *MessageBoxWFn)(HWND, LPCWSTR, LPCWSTR, UINT);
typedef int(WINAPI *MessageBoxAFn)(HWND, LPCSTR, LPCSTR, UINT);
typedef int(WINAPI *MessageBoxExWFn)(HWND, LPCWSTR, LPCWSTR, UINT, WORD);
typedef int(WINAPI *MessageBoxExAFn)(HWND, LPCSTR, LPCSTR, UINT, WORD);
typedef INT_PTR(WINAPI *DialogBoxParamWFn)(HINSTANCE, LPCWSTR, HWND, DLGPROC, LPARAM);
typedef INT_PTR(WINAPI *DialogBoxParamAFn)(HINSTANCE, LPCSTR, HWND, DLGPROC, LPARAM);
typedef INT_PTR(WINAPI *DialogBoxIndirectParamWFn)(HINSTANCE, LPCDLGTEMPLATEW, HWND, DLGPROC, LPARAM);
typedef INT_PTR(WINAPI *DialogBoxIndirectParamAFn)(HINSTANCE, LPCDLGTEMPLATEA, HWND, DLGPROC, LPARAM);
typedef HRESULT(WINAPI *TaskDialogIndirectFn)(const TASKDIALOGCONFIG *, int *, int *, BOOL *);
typedef HWND(WINAPI *CreateWindowExWFn)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
typedef HWND(WINAPI *CreateWindowExAFn)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
typedef BOOL(WINAPI *ShowWindowFn)(HWND, int);
typedef BOOL(WINAPI *ShowWindowAsyncFn)(HWND, int);
typedef BOOL(WINAPI *SetWindowPosFn)(HWND, HWND, int, int, int, int, UINT);
typedef BOOL(WINAPI *DestroyWindowFn)(HWND);
typedef BOOL(WINAPI *SetWindowTextWFn)(HWND, LPCWSTR);
typedef BOOL(WINAPI *SetWindowTextAFn)(HWND, LPCSTR);
typedef BOOL(WINAPI *GetFileNameFn)(void *);

MessageBoxWFn g_orig_MessageBoxW = nullptr;
MessageBoxAFn g_orig_MessageBoxA = nullptr;
MessageBoxExWFn g_orig_MessageBoxExW = nullptr;
MessageBoxExAFn g_orig_MessageBoxExA = nullptr;
DialogBoxParamWFn g_orig_DialogBoxParamW = nullptr;
DialogBoxParamAFn g_orig_DialogBoxParamA = nullptr;
DialogBoxIndirectParamWFn g_orig_DialogBoxIndirectParamW = nullptr;
DialogBoxIndirectParamAFn g_orig_DialogBoxIndirectParamA = nullptr;
TaskDialogIndirectFn g_orig_TaskDialogIndirect = nullptr;
CreateWindowExWFn g_orig_CreateWindowExW = nullptr;
CreateWindowExAFn g_orig_CreateWindowExA = nullptr;
ShowWindowFn g_orig_ShowWindow = nullptr;
ShowWindowAsyncFn g_orig_ShowWindowAsync = nullptr;
SetWindowPosFn g_orig_SetWindowPos = nullptr;
DestroyWindowFn g_orig_DestroyWindow = nullptr;
SetWindowTextWFn g_orig_SetWindowTextW = nullptr;
SetWindowTextAFn g_orig_SetWindowTextA = nullptr;
GetFileNameFn g_orig_GetOpenFileNameW = nullptr;
GetFileNameFn g_orig_GetSaveFileNameW = nullptr;
GetFileNameFn g_orig_GetOpenFileNameA = nullptr;
GetFileNameFn g_orig_GetSaveFileNameA = nullptr;

bool IsIgnoredSystemWindowClass(const wchar_t *cls)
{
    if (!cls || !*cls)
        return true;
    return _wcsicmp(cls, L"AutoHotkey") == 0 ||
           _wcsicmp(cls, L"IME") == 0 ||
           _wcsicmp(cls, L"MSCTFIME UI") == 0;
}

void PruneDeadWindowsLocked(HWND also_remove = nullptr)
{
    g_tracked_windows.erase(
        std::remove_if(g_tracked_windows.begin(), g_tracked_windows.end(),
                       [also_remove](const TrackedWindow &w) {
                           return !w.hwnd || w.hwnd == also_remove || !IsWindow(w.hwnd);
                       }),
        g_tracked_windows.end());

    if (also_remove)
        g_cached_texts.erase(also_remove);
    for (auto it = g_cached_texts.begin(); it != g_cached_texts.end();)
    {
        if (!it->first || !IsWindow(it->first))
            it = g_cached_texts.erase(it);
        else
            ++it;
    }
}

void RecordTrackedWindow(HWND hwnd, bool suppressed_show, int show_cmd, const wchar_t *hint_cls = nullptr,
                         const wchar_t *hint_title = nullptr)
{
    if (!hwnd || !IsWindow(hwnd))
        return;
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if (style & WS_CHILD)
        return;

    wchar_t cls_buf[128]{};
    GetClassNameW(hwnd, cls_buf, _countof(cls_buf));
    const wchar_t *cls = cls_buf[0] ? cls_buf : (hint_cls ? hint_cls : L"");
    if (IsIgnoredSystemWindowClass(cls))
        return;

    wchar_t title_buf[512]{};
    DWORD_PTR copied = 0;
    if (SendMessageTimeoutW(hwnd, WM_GETTEXT, (WPARAM)_countof(title_buf), (LPARAM)title_buf,
                            SMTO_ABORTIFHUNG, 200, &copied) && copied > 0)
    {
        // ok
    }
    else if (hint_title)
    {
        wcsncpy_s(title_buf, hint_title, _TRUNCATE);
    }

    std::lock_guard<std::mutex> lock(g_wnd_mu);
    PruneDeadWindowsLocked();
    for (auto &w : g_tracked_windows)
    {
        if (w.hwnd == hwnd)
        {
            w.cls = cls;
            if (title_buf[0]) w.title = title_buf;
            if (suppressed_show) w.suppressed_show = true;
            if (show_cmd > 0) w.last_show_cmd = show_cmd;
            return;
        }
    }
    TrackedWindow tw;
    tw.hwnd = hwnd;
    tw.cls = cls;
    tw.title = title_buf;
    tw.suppressed_show = suppressed_show;
    tw.last_show_cmd = show_cmd > 0 ? show_cmd : SW_SHOW;
    g_tracked_windows.push_back(std::move(tw));
}

void ClearSuppressedFlag(HWND hwnd)
{
    std::lock_guard<std::mutex> lock(g_wnd_mu);
    for (auto &w : g_tracked_windows)
    {
        if (w.hwnd == hwnd)
        {
            w.suppressed_show = false;
            break;
        }
    }
}

void CacheWindowText(HWND hwnd, const std::wstring &txt)
{
    if (!hwnd || !IsWindow(hwnd))
        return;
    std::lock_guard<std::mutex> lock(g_wnd_mu);
    if (g_cached_texts.size() > 128)
        PruneDeadWindowsLocked();
    g_cached_texts[hwnd] = txt;
}

std::wstring AcpToWide(const char *s)
{
    if (!s || !*s)
        return std::wstring();
    int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 1)
        return std::wstring();
    std::wstring out((size_t)(n - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, &out[0], n);
    return out;
}

int ChooseMessageBoxButton(UINT uType)
{
    UINT mb = uType & MB_TYPEMASK;
    switch (mb)
    {
    case MB_YESNO:
    case MB_YESNOCANCEL:
        return IDYES;
    case MB_ABORTRETRYIGNORE:
        return IDIGNORE;
    case MB_RETRYCANCEL:
        return IDCANCEL;
    case MB_CANCELTRYCONTINUE:
        return IDCONTINUE;
    case MB_OKCANCEL:
    case MB_OK:
    default:
        return IDOK;
    }
}

void EmitDialog(const std::wstring &title, const std::wstring &msg, bool is_interp, int btn)
{
    DialogCallback cb = nullptr;
    void *ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        cb = g_cb;
        ctx = g_cb_ctx;
    }
    if (cb)
    {
        DialogEvent ev;
        ev.title = title;
        ev.message = msg;
        ev.is_interpreter = is_interp;
        ev.chosen_button = btn;
        cb(ev, ctx);
    }
}

int WINAPI Hook_MessageBoxW(HWND hWnd, LPCWSTR lpText, LPCWSTR lpCaption, UINT uType)
{
    std::wstring msg = lpText ? lpText : L"";
    std::wstring title = lpCaption ? lpCaption : L"";
    bool is_interp = LooksLikeInterpreterMessage(msg);
    if (is_interp || g_suppress_all.load(std::memory_order_relaxed))
    {
        int btn = ChooseMessageBoxButton(uType);
        EmitDialog(title, msg, is_interp, btn);
        return btn;
    }
    return g_orig_MessageBoxW ? g_orig_MessageBoxW(hWnd, lpText, lpCaption, uType) : IDOK;
}

int WINAPI Hook_MessageBoxA(HWND hWnd, LPCSTR lpText, LPCSTR lpCaption, UINT uType)
{
    std::wstring msg = AcpToWide(lpText);
    std::wstring title = AcpToWide(lpCaption);
    bool is_interp = LooksLikeInterpreterMessage(msg);
    if (is_interp || g_suppress_all.load(std::memory_order_relaxed))
    {
        int btn = ChooseMessageBoxButton(uType);
        EmitDialog(title, msg, is_interp, btn);
        return btn;
    }
    return g_orig_MessageBoxA ? g_orig_MessageBoxA(hWnd, lpText, lpCaption, uType) : IDOK;
}

int WINAPI Hook_MessageBoxExW(HWND hWnd, LPCWSTR lpText, LPCWSTR lpCaption, UINT uType, WORD wLangId)
{
    std::wstring msg = lpText ? lpText : L"";
    std::wstring title = lpCaption ? lpCaption : L"";
    bool is_interp = LooksLikeInterpreterMessage(msg);
    if (is_interp || g_suppress_all.load(std::memory_order_relaxed))
    {
        int btn = ChooseMessageBoxButton(uType);
        EmitDialog(title, msg, is_interp, btn);
        return btn;
    }
    return g_orig_MessageBoxExW ? g_orig_MessageBoxExW(hWnd, lpText, lpCaption, uType, wLangId) : IDOK;
}

int WINAPI Hook_MessageBoxExA(HWND hWnd, LPCSTR lpText, LPCSTR lpCaption, UINT uType, WORD wLangId)
{
    std::wstring msg = AcpToWide(lpText);
    std::wstring title = AcpToWide(lpCaption);
    bool is_interp = LooksLikeInterpreterMessage(msg);
    if (is_interp || g_suppress_all.load(std::memory_order_relaxed))
    {
        int btn = ChooseMessageBoxButton(uType);
        EmitDialog(title, msg, is_interp, btn);
        return btn;
    }
    return g_orig_MessageBoxExA ? g_orig_MessageBoxExA(hWnd, lpText, lpCaption, uType, wLangId) : IDOK;
}

struct DlgProxyFrame {
    HWND hwnd = nullptr;
    DLGPROC orig_proc = nullptr;
    LPARAM orig_lparam = 0;
    bool intercepted = false;
};

thread_local std::deque<DlgProxyFrame> tls_dlg_frames;

struct DlgFrameGuard {
    bool active = true;
    explicit DlgFrameGuard(DLGPROC proc, LPARAM lp) {
        tls_dlg_frames.push_back(DlgProxyFrame{nullptr, proc, lp, false});
    }
    ~DlgFrameGuard() {
        if (active && !tls_dlg_frames.empty())
            tls_dlg_frames.pop_back();
    }
};

std::wstring ReadControlText(HWND hwnd)
{
    int len = (int)SendMessageW(hwnd, WM_GETTEXTLENGTH, 0, 0);
    if (len <= 0)
        return std::wstring();
    if (len > 65536)
        len = 65536;
    std::wstring buf((size_t)len + 1, L'\0');
    LRESULT copied = SendMessageW(hwnd, WM_GETTEXT, (WPARAM)buf.size(), (LPARAM)&buf[0]);
    if (copied > 0)
        buf.resize((size_t)copied);
    else
        buf.clear();
    return buf;
}

struct DlgScan {
    std::wstring longest_text;
    int best_btn_id = 0;
    int best_rank = 0;
    int fallback_btn_id = 0;
};

BOOL CALLBACK EnumDlgChildProc(HWND child, LPARAM lp)
{
    DlgScan *scan = (DlgScan *)lp;
    wchar_t cls[64]{};
    GetClassNameW(child, cls, 63);
    std::wstring txt = ReadControlText(child);

    if (_wcsicmp(cls, L"Button") == 0)
    {
        LONG style = GetWindowLongW(child, GWL_STYLE);
        // Ignore explicitly hidden buttons (e.g., ErrorBoxProc hides Continue on fatal errors).
        if (!(style & WS_VISIBLE))
            return TRUE;

        int ctrl_id = GetDlgCtrlID(child);
        if (!scan->fallback_btn_id || ctrl_id == IDCANCEL)
            scan->fallback_btn_id = ctrl_id;

        std::wstring plain;
        for (wchar_t c : txt)
            if (c != L'&')
                plain += c;

        int rank = 0;
        if (_wcsicmp(plain.c_str(), L"Continue") == 0)
            rank = 5;
        else if (_wcsicmp(plain.c_str(), L"Yes") == 0)
            rank = 4;
        else if (_wcsicmp(plain.c_str(), L"OK") == 0)
            rank = 3;
        else if (_wcsicmp(plain.c_str(), L"Close") == 0)
            rank = 2;
        else if (_wcsicmp(plain.c_str(), L"Abort") == 0 || _wcsicmp(plain.c_str(), L"ExitApp") == 0)
            rank = 1;

        if (rank > scan->best_rank)
        {
            scan->best_rank = rank;
            scan->best_btn_id = ctrl_id;
        }
        return TRUE;
    }

    if (txt.size() > scan->longest_text.size())
        scan->longest_text = txt;
    return TRUE;
}

INT_PTR CALLBACK ProxyDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp)
{
    if (tls_dlg_frames.empty())
        return FALSE;

    DlgProxyFrame *frame_ptr = nullptr;
    for (auto it = tls_dlg_frames.rbegin(); it != tls_dlg_frames.rend(); ++it)
    {
        if (it->hwnd == hDlg)
        {
            frame_ptr = &(*it);
            break;
        }
    }
    if (!frame_ptr)
    {
        for (auto it = tls_dlg_frames.rbegin(); it != tls_dlg_frames.rend(); ++it)
        {
            if (it->hwnd == nullptr)
            {
                it->hwnd = hDlg;
                frame_ptr = &(*it);
                break;
            }
        }
    }
    if (!frame_ptr)
        frame_ptr = &tls_dlg_frames.back();

    DLGPROC orig_proc = frame_ptr->orig_proc;
    LPARAM orig_lparam = frame_ptr->orig_lparam;

    if (msg == WM_INITDIALOG)
    {
        INT_PTR orig_ret = orig_proc ? orig_proc(hDlg, msg, wp, orig_lparam) : TRUE;

        DlgScan scan;
        EnumChildWindows(hDlg, EnumDlgChildProc, (LPARAM)&scan);
        if (scan.longest_text.empty())
            scan.longest_text = ReadControlText(hDlg);
        std::wstring title = ReadControlText(hDlg);

        bool is_interp = LooksLikeInterpreterMessage(scan.longest_text);
        if (is_interp || g_suppress_all.load(std::memory_order_relaxed))
        {
            int btn = scan.best_btn_id ? scan.best_btn_id : (scan.fallback_btn_id ? scan.fallback_btn_id : IDCANCEL);
            EmitDialog(title, scan.longest_text, is_interp, btn);
            // Re-lookup frame by HWND in case orig_proc spawned a nested modal dialog
            for (auto it = tls_dlg_frames.rbegin(); it != tls_dlg_frames.rend(); ++it)
            {
                if (it->hwnd == hDlg)
                {
                    it->intercepted = true;
                    break;
                }
            }
            EndDialog(hDlg, (INT_PTR)btn);
            return FALSE;
        }
        return orig_ret;
    }

    if (msg == WM_WINDOWPOSCHANGING && frame_ptr->intercepted && lp)
    {
        WINDOWPOS *pos = (WINDOWPOS *)lp;
        pos->flags &= ~SWP_SHOWWINDOW;
    }

    if (orig_proc)
        return orig_proc(hDlg, msg, wp, lp);
    return FALSE;
}

INT_PTR WINAPI Hook_DialogBoxParamW(HINSTANCE hInst, LPCWSTR lpTemplate, HWND hParent,
                                     DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    if (!g_orig_DialogBoxParamW)
        return -1;
    DlgFrameGuard guard(lpDialogFunc, dwInitParam);
    return g_orig_DialogBoxParamW(hInst, lpTemplate, hParent, ProxyDlgProc, dwInitParam);
}

INT_PTR WINAPI Hook_DialogBoxParamA(HINSTANCE hInst, LPCSTR lpTemplate, HWND hParent,
                                     DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    if (!g_orig_DialogBoxParamA)
        return -1;
    DlgFrameGuard guard(lpDialogFunc, dwInitParam);
    return g_orig_DialogBoxParamA(hInst, lpTemplate, hParent, ProxyDlgProc, dwInitParam);
}

INT_PTR WINAPI Hook_DialogBoxIndirectParamW(HINSTANCE hInst, LPCDLGTEMPLATEW hTemplate, HWND hParent,
                                             DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    if (!g_orig_DialogBoxIndirectParamW)
        return -1;
    DlgFrameGuard guard(lpDialogFunc, dwInitParam);
    return g_orig_DialogBoxIndirectParamW(hInst, hTemplate, hParent, ProxyDlgProc, dwInitParam);
}

INT_PTR WINAPI Hook_DialogBoxIndirectParamA(HINSTANCE hInst, LPCDLGTEMPLATEA hTemplate, HWND hParent,
                                             DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    if (!g_orig_DialogBoxIndirectParamA)
        return -1;
    DlgFrameGuard guard(lpDialogFunc, dwInitParam);
    return g_orig_DialogBoxIndirectParamA(hInst, hTemplate, hParent, ProxyDlgProc, dwInitParam);
}

HRESULT WINAPI Hook_TaskDialogIndirect(const TASKDIALOGCONFIG *pTaskConfig, int *pnButton,
                                       int *pnRadioButton, BOOL *pfVerificationFlagChecked)
{
    if (pTaskConfig)
    {
        auto safe_td_str = [&](PCWSTR p) -> std::wstring {
            if (!p)
                return std::wstring();
            if ((ULONG_PTR)p > 0xFFFFu)
                return p;
            if (pTaskConfig->hInstance)
            {
                wchar_t buf[512]{};
                int n = LoadStringW(pTaskConfig->hInstance, (UINT)(ULONG_PTR)p, buf, _countof(buf));
                if (n > 0)
                    return std::wstring(buf, (size_t)n);
            }
            return std::wstring();
        };

        std::wstring msg = safe_td_str(pTaskConfig->pszContent);
        std::wstring main_inst = safe_td_str(pTaskConfig->pszMainInstruction);
        if (!main_inst.empty())
        {
            if (!msg.empty())
                msg = main_inst + L"\n" + msg;
            else
                msg = main_inst;
        }
        std::wstring title = safe_td_str(pTaskConfig->pszWindowTitle);
        bool is_interp = LooksLikeInterpreterMessage(msg);
        if (is_interp || g_suppress_all.load(std::memory_order_relaxed))
        {
            int btn = IDOK;
            if (pTaskConfig->dwCommonButtons != 0)
            {
                if (pTaskConfig->dwCommonButtons & TDCBF_YES_BUTTON)
                    btn = IDYES;
                else if (pTaskConfig->dwCommonButtons & TDCBF_OK_BUTTON)
                    btn = IDOK;
                else if (pTaskConfig->dwCommonButtons & TDCBF_CLOSE_BUTTON)
                    btn = IDCLOSE;
                else if (pTaskConfig->dwCommonButtons & TDCBF_CANCEL_BUTTON)
                    btn = IDCANCEL;
            }
            else if (pTaskConfig->nDefaultButton != 0)
            {
                btn = pTaskConfig->nDefaultButton;
            }
            else if (pTaskConfig->cButtons > 0 && pTaskConfig->pButtons)
            {
                btn = pTaskConfig->pButtons[0].nButtonID;
            }
            EmitDialog(title, msg, is_interp, btn);
            if (pnButton)
                *pnButton = btn;
            if (pnRadioButton)
                *pnRadioButton = 0;
            if (pfVerificationFlagChecked)
                *pfVerificationFlagChecked = FALSE;
            return S_OK;
        }
    }
    return g_orig_TaskDialogIndirect
               ? g_orig_TaskDialogIndirect(pTaskConfig, pnButton, pnRadioButton, pfVerificationFlagChecked)
               : E_FAIL;
}

void InvokeExitCallbackOnce(UINT code)
{
    ExitCallback cb = nullptr;
    void *ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        cb = g_exit_cb;
        ctx = g_exit_ctx;
        g_exit_cb = nullptr; // fire at most once
    }
    if (cb)
        cb(code, ctx);
}

void WINAPI Hook_ExitProcess(UINT uExitCode)
{
    InvokeExitCallbackOnce(uExitCode);
    if (g_orig_ExitProcess)
        g_orig_ExitProcess(uExitCode);
    TerminateProcess(GetCurrentProcess(), uExitCode);
}

HWND WINAPI Hook_CreateWindowExW(DWORD dwExStyle, LPCWSTR lpClassName, LPCWSTR lpWindowName,
                                 DWORD dwStyle, int X, int Y, int nWidth, int nHeight,
                                 HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam)
{
    bool top_level = !(dwStyle & WS_CHILD);
    bool orig_visible = (dwStyle & WS_VISIBLE) != 0;
    if (top_level && orig_visible && !g_render_gui.load(std::memory_order_relaxed) &&
        tls_in_render_override == 0)
    {
        dwStyle &= ~WS_VISIBLE;
    }
    HWND ret = g_orig_CreateWindowExW
                   ? g_orig_CreateWindowExW(dwExStyle, lpClassName, lpWindowName, dwStyle,
                                            X, Y, nWidth, nHeight, hWndParent, hMenu, hInstance, lpParam)
                   : nullptr;
    if (ret)
    {
        if (lpWindowName)
        {
            std::wstring existing;
            if (!GetCachedWindowText(ret, existing))
                CacheWindowText(ret, lpWindowName);
        }
        if (top_level)
        {
            const wchar_t *hint_cls = ((ULONG_PTR)lpClassName > 0xFFFFu) ? lpClassName : nullptr;
            RecordTrackedWindow(ret, orig_visible && !g_render_gui.load(std::memory_order_relaxed) && tls_in_render_override == 0,
                                SW_SHOW, hint_cls, lpWindowName);
        }
    }
    return ret;
}

HWND WINAPI Hook_CreateWindowExA(DWORD dwExStyle, LPCSTR lpClassName, LPCSTR lpWindowName,
                                 DWORD dwStyle, int X, int Y, int nWidth, int nHeight,
                                 HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam)
{
    bool top_level = !(dwStyle & WS_CHILD);
    bool orig_visible = (dwStyle & WS_VISIBLE) != 0;
    if (top_level && orig_visible && !g_render_gui.load(std::memory_order_relaxed) &&
        tls_in_render_override == 0)
    {
        dwStyle &= ~WS_VISIBLE;
    }
    HWND ret = g_orig_CreateWindowExA
                   ? g_orig_CreateWindowExA(dwExStyle, lpClassName, lpWindowName, dwStyle,
                                            X, Y, nWidth, nHeight, hWndParent, hMenu, hInstance, lpParam)
                   : nullptr;
    if (ret)
    {
        std::wstring hint_title = AcpToWide(lpWindowName);
        if (lpWindowName)
        {
            std::wstring existing;
            if (!GetCachedWindowText(ret, existing))
                CacheWindowText(ret, hint_title);
        }
        if (top_level)
        {
            std::wstring hint_cls = ((ULONG_PTR)lpClassName > 0xFFFFu) ? AcpToWide(lpClassName) : std::wstring();
            RecordTrackedWindow(ret, orig_visible && !g_render_gui.load(std::memory_order_relaxed) && tls_in_render_override == 0,
                                SW_SHOW, hint_cls.empty() ? nullptr : hint_cls.c_str(),
                                hint_title.empty() ? nullptr : hint_title.c_str());
        }
    }
    return ret;
}

BOOL WINAPI Hook_ShowWindow(HWND hWnd, int nCmdShow)
{
    LONG_PTR style = hWnd ? GetWindowLongPtrW(hWnd, GWL_STYLE) : 0;
    if (hWnd && !(style & WS_CHILD) && nCmdShow != SW_HIDE &&
        !g_render_gui.load(std::memory_order_relaxed) && tls_in_render_override == 0)
    {
        RecordTrackedWindow(hWnd, true, nCmdShow);
        return FALSE;
    }
    return g_orig_ShowWindow ? g_orig_ShowWindow(hWnd, nCmdShow) : FALSE;
}

BOOL WINAPI Hook_ShowWindowAsync(HWND hWnd, int nCmdShow)
{
    LONG_PTR style = hWnd ? GetWindowLongPtrW(hWnd, GWL_STYLE) : 0;
    if (hWnd && !(style & WS_CHILD) && nCmdShow != SW_HIDE &&
        !g_render_gui.load(std::memory_order_relaxed) && tls_in_render_override == 0)
    {
        RecordTrackedWindow(hWnd, true, nCmdShow);
        return FALSE;
    }
    return g_orig_ShowWindowAsync ? g_orig_ShowWindowAsync(hWnd, nCmdShow) : FALSE;
}

BOOL WINAPI Hook_SetWindowPos(HWND hWnd, HWND hWndInsertAfter, int X, int Y, int cx, int cy, UINT uFlags)
{
    LONG_PTR style = hWnd ? GetWindowLongPtrW(hWnd, GWL_STYLE) : 0;
    if (hWnd && !(style & WS_CHILD) && (uFlags & SWP_SHOWWINDOW) &&
        !g_render_gui.load(std::memory_order_relaxed) && tls_in_render_override == 0)
    {
        RecordTrackedWindow(hWnd, true, SW_SHOW);
        uFlags &= ~SWP_SHOWWINDOW;
    }
    return g_orig_SetWindowPos
               ? g_orig_SetWindowPos(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags)
               : FALSE;
}

BOOL WINAPI Hook_SetWindowTextW(HWND hWnd, LPCWSTR lpString)
{
    if (hWnd)
        CacheWindowText(hWnd, lpString ? lpString : L"");
    return g_orig_SetWindowTextW ? g_orig_SetWindowTextW(hWnd, lpString) : FALSE;
}

BOOL WINAPI Hook_SetWindowTextA(HWND hWnd, LPCSTR lpString)
{
    if (hWnd)
        CacheWindowText(hWnd, AcpToWide(lpString));
    return g_orig_SetWindowTextA ? g_orig_SetWindowTextA(hWnd, lpString) : FALSE;
}

BOOL WINAPI Hook_DestroyWindow(HWND hWnd)
{
    BOOL ok = g_orig_DestroyWindow ? g_orig_DestroyWindow(hWnd) : DestroyWindow(hWnd);
    if (ok || (hWnd && !IsWindow(hWnd)))
    {
        std::lock_guard<std::mutex> lock(g_wnd_mu);
        PruneDeadWindowsLocked(hWnd);
    }
    return ok;
}

BOOL WINAPI Hook_GetOpenFileNameW(void *ofn)
{
    if (g_suppress_all.load(std::memory_order_relaxed))
    {
        EmitDialog(L"FileSelect", L"[FileSelect suppressed]", false, IDCANCEL);
        return FALSE;
    }
    return g_orig_GetOpenFileNameW ? g_orig_GetOpenFileNameW(ofn) : FALSE;
}

BOOL WINAPI Hook_GetSaveFileNameW(void *ofn)
{
    if (g_suppress_all.load(std::memory_order_relaxed))
    {
        EmitDialog(L"FileSave", L"[FileSave suppressed]", false, IDCANCEL);
        return FALSE;
    }
    return g_orig_GetSaveFileNameW ? g_orig_GetSaveFileNameW(ofn) : FALSE;
}

BOOL WINAPI Hook_GetOpenFileNameA(void *ofn)
{
    if (g_suppress_all.load(std::memory_order_relaxed))
    {
        EmitDialog(L"FileSelect", L"[FileSelect suppressed]", false, IDCANCEL);
        return FALSE;
    }
    return g_orig_GetOpenFileNameA ? g_orig_GetOpenFileNameA(ofn) : FALSE;
}

BOOL WINAPI Hook_GetSaveFileNameA(void *ofn)
{
    if (g_suppress_all.load(std::memory_order_relaxed))
    {
        EmitDialog(L"FileSave", L"[FileSave suppressed]", false, IDCANCEL);
        return FALSE;
    }
    return g_orig_GetSaveFileNameA ? g_orig_GetSaveFileNameA(ofn) : FALSE;
}

void __cdecl Hook_CrtExit(int status)
{
    InvokeExitCallbackOnce((UINT)status);
    if (g_orig_CrtExit)
        g_orig_CrtExit(status);
    TerminateProcess(GetCurrentProcess(), (UINT)status);
}

void __cdecl Hook_CrtUnderscoreExit(int status)
{
    InvokeExitCallbackOnce((UINT)status);
    if (g_orig_CrtUnderscoreExit)
        g_orig_CrtUnderscoreExit(status);
    TerminateProcess(GetCurrentProcess(), (UINT)status);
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
        bool is_user32 = _stricmp(dll, "user32.dll") == 0;
        bool is_comctl = _stricmp(dll, "comctl32.dll") == 0;
        bool is_comdlg = _stricmp(dll, "comdlg32.dll") == 0;
        bool is_kernel32 = _stricmp(dll, "kernel32.dll") == 0;
        bool is_crt = (_strnicmp(dll, "api-ms-win-crt-runtime-", 23) == 0 ||
                       _strnicmp(dll, "ucrtbase", 8) == 0 ||
                       _strnicmp(dll, "msvcr", 5) == 0);
        if (!is_user32 && !is_comctl && !is_comdlg && !is_kernel32 && !is_crt)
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

            if (is_user32)
            {
                if (strcmp(fn, "MessageBoxW") == 0)
                    PatchSlot(slot, (void *)&Hook_MessageBoxW, (void **)&g_orig_MessageBoxW);
                else if (strcmp(fn, "MessageBoxA") == 0)
                    PatchSlot(slot, (void *)&Hook_MessageBoxA, (void **)&g_orig_MessageBoxA);
                else if (strcmp(fn, "MessageBoxExW") == 0)
                    PatchSlot(slot, (void *)&Hook_MessageBoxExW, (void **)&g_orig_MessageBoxExW);
                else if (strcmp(fn, "MessageBoxExA") == 0)
                    PatchSlot(slot, (void *)&Hook_MessageBoxExA, (void **)&g_orig_MessageBoxExA);
                else if (strcmp(fn, "DialogBoxParamW") == 0)
                    PatchSlot(slot, (void *)&Hook_DialogBoxParamW, (void **)&g_orig_DialogBoxParamW);
                else if (strcmp(fn, "DialogBoxParamA") == 0)
                    PatchSlot(slot, (void *)&Hook_DialogBoxParamA, (void **)&g_orig_DialogBoxParamA);
                else if (strcmp(fn, "DialogBoxIndirectParamW") == 0)
                    PatchSlot(slot, (void *)&Hook_DialogBoxIndirectParamW, (void **)&g_orig_DialogBoxIndirectParamW);
                else if (strcmp(fn, "DialogBoxIndirectParamA") == 0)
                    PatchSlot(slot, (void *)&Hook_DialogBoxIndirectParamA, (void **)&g_orig_DialogBoxIndirectParamA);
                else if (strcmp(fn, "CreateWindowExW") == 0)
                    PatchSlot(slot, (void *)&Hook_CreateWindowExW, (void **)&g_orig_CreateWindowExW);
                else if (strcmp(fn, "CreateWindowExA") == 0)
                    PatchSlot(slot, (void *)&Hook_CreateWindowExA, (void **)&g_orig_CreateWindowExA);
                else if (strcmp(fn, "ShowWindow") == 0)
                    PatchSlot(slot, (void *)&Hook_ShowWindow, (void **)&g_orig_ShowWindow);
                else if (strcmp(fn, "ShowWindowAsync") == 0)
                    PatchSlot(slot, (void *)&Hook_ShowWindowAsync, (void **)&g_orig_ShowWindowAsync);
                else if (strcmp(fn, "SetWindowPos") == 0)
                    PatchSlot(slot, (void *)&Hook_SetWindowPos, (void **)&g_orig_SetWindowPos);
                else if (strcmp(fn, "SetWindowTextW") == 0)
                    PatchSlot(slot, (void *)&Hook_SetWindowTextW, (void **)&g_orig_SetWindowTextW);
                else if (strcmp(fn, "SetWindowTextA") == 0)
                    PatchSlot(slot, (void *)&Hook_SetWindowTextA, (void **)&g_orig_SetWindowTextA);
                else if (strcmp(fn, "DestroyWindow") == 0)
                    PatchSlot(slot, (void *)&Hook_DestroyWindow, (void **)&g_orig_DestroyWindow);
            }
            else if (is_comctl)
            {
                if (strcmp(fn, "TaskDialogIndirect") == 0)
                    PatchSlot(slot, (void *)&Hook_TaskDialogIndirect, (void **)&g_orig_TaskDialogIndirect);
            }
            else if (is_comdlg)
            {
                if (strcmp(fn, "GetOpenFileNameW") == 0)
                    PatchSlot(slot, (void *)&Hook_GetOpenFileNameW, (void **)&g_orig_GetOpenFileNameW);
                else if (strcmp(fn, "GetSaveFileNameW") == 0)
                    PatchSlot(slot, (void *)&Hook_GetSaveFileNameW, (void **)&g_orig_GetSaveFileNameW);
                else if (strcmp(fn, "GetOpenFileNameA") == 0)
                    PatchSlot(slot, (void *)&Hook_GetOpenFileNameA, (void **)&g_orig_GetOpenFileNameA);
                else if (strcmp(fn, "GetSaveFileNameA") == 0)
                    PatchSlot(slot, (void *)&Hook_GetSaveFileNameA, (void **)&g_orig_GetSaveFileNameA);
            }
            else if (is_kernel32)
            {
                if (strcmp(fn, "ExitProcess") == 0)
                    PatchSlot(slot, (void *)&Hook_ExitProcess, (void **)&g_orig_ExitProcess);
            }
            else if (is_crt)
            {
                if (strcmp(fn, "exit") == 0)
                    PatchSlot(slot, (void *)&Hook_CrtExit, (void **)&g_orig_CrtExit);
                else if (strcmp(fn, "_exit") == 0)
                    PatchSlot(slot, (void *)&Hook_CrtUnderscoreExit, (void **)&g_orig_CrtUnderscoreExit);
            }
        }
    }
}

} // namespace

bool LooksLikeInterpreterMessage(const std::wstring &message)
{
    static const wchar_t *kMarks[] = {
        L"\u25B6",
        L"--->",
        L"Line#",
        L"Try to continue anyway?",
        L"Script file not found.",
        L"Call to nonexistent function.",
        L"The program will exit.",
        L"For more details, read the documentation",
        L"Failed to connect to an active debugger client.",
        L"An internal error has occurred in the debugger engine.",
        L"Continue running the script without the debugger?"
    };
    for (const wchar_t *m : kMarks)
        if (message.find(m) != std::wstring::npos)
            return true;
    return false;
}

bool Install(bool suppress_all_dialogs, bool render_gui, DialogCallback cb, void *ctx,
             ExitCallback exit_cb, void *exit_ctx)
{
    std::lock_guard<std::mutex> lock(g_mu);
    g_suppress_all.store(suppress_all_dialogs, std::memory_order_relaxed);
    g_render_gui.store(render_gui, std::memory_order_relaxed);
    g_cb = cb;
    g_cb_ctx = ctx;
    g_exit_cb = exit_cb;
    g_exit_ctx = exit_ctx;
    if (g_installed)
        return true;

    PatchModuleIat(GetModuleHandleW(nullptr));

    // Also patch AutoHotkey*.dll if loaded (AHK_H)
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

void Uninstall()
{
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_installed)
        return;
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
    {
        std::lock_guard<std::mutex> wlock(g_wnd_mu);
        g_tracked_windows.clear();
        g_cached_texts.clear();
    }
    g_installed = false;
    g_cb = nullptr;
    g_cb_ctx = nullptr;
    g_exit_cb = nullptr;
    g_exit_ctx = nullptr;
    g_orig_ExitProcess = nullptr;
    g_orig_CrtExit = nullptr;
    g_orig_CrtUnderscoreExit = nullptr;
    g_orig_MessageBoxW = nullptr;
    g_orig_MessageBoxA = nullptr;
    g_orig_MessageBoxExW = nullptr;
    g_orig_MessageBoxExA = nullptr;
    g_orig_DialogBoxParamW = nullptr;
    g_orig_DialogBoxParamA = nullptr;
    g_orig_DialogBoxIndirectParamW = nullptr;
    g_orig_DialogBoxIndirectParamA = nullptr;
    g_orig_TaskDialogIndirect = nullptr;
    g_orig_CreateWindowExW = nullptr;
    g_orig_CreateWindowExA = nullptr;
    g_orig_ShowWindow = nullptr;
    g_orig_ShowWindowAsync = nullptr;
    g_orig_SetWindowPos = nullptr;
    g_orig_DestroyWindow = nullptr;
    g_orig_SetWindowTextW = nullptr;
    g_orig_SetWindowTextA = nullptr;
    g_orig_GetOpenFileNameW = nullptr;
    g_orig_GetSaveFileNameW = nullptr;
    g_orig_GetOpenFileNameA = nullptr;
    g_orig_GetSaveFileNameA = nullptr;
}

// .NET targets (Keysharp) reach user32 through P/Invoke marshal stubs, which bypass
// the PE IAT, so the IAT hooks above never see their dialogs. Install the same
// MessageBox detours as inline trampolines on the real user32 functions instead.
bool InstallInlineUser32Hooks()
{
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_inline_installed)
        return true;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32)
        u32 = LoadLibraryW(L"user32.dll");
    if (!u32)
        return false;
    struct Entry { const char *name; void *detour; void **orig; };
    const Entry entries[] = {
        {"MessageBoxW", (void *)&Hook_MessageBoxW, (void **)&g_orig_MessageBoxW},
        {"MessageBoxA", (void *)&Hook_MessageBoxA, (void **)&g_orig_MessageBoxA},
        {"MessageBoxExW", (void *)&Hook_MessageBoxExW, (void **)&g_orig_MessageBoxExW},
        {"MessageBoxExA", (void *)&Hook_MessageBoxExA, (void **)&g_orig_MessageBoxExA},
        // GUI rendering suppression (memory-only GUI): .NET WinForms creates/shows windows
        // via P/Invoke, so the IAT GUI hooks miss them; hook the real user32 functions.
        {"CreateWindowExW", (void *)&Hook_CreateWindowExW, (void **)&g_orig_CreateWindowExW},
        {"ShowWindow", (void *)&Hook_ShowWindow, (void **)&g_orig_ShowWindow},
        {"ShowWindowAsync", (void *)&Hook_ShowWindowAsync, (void **)&g_orig_ShowWindowAsync},
        {"SetWindowPos", (void *)&Hook_SetWindowPos, (void **)&g_orig_SetWindowPos},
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
    return any;
}

void UninstallInlineUser32Hooks()
{
    std::lock_guard<std::mutex> lock(g_mu);
    for (auto &h : g_inline_hooks)
        hook::Remove(h);
    g_inline_hooks.clear();
    g_inline_installed = false;
}

// .NET exits via P/Invoke ExitProcess (bypasses the IAT hook), so the final_trace /
// final_key_history flush would never fire. Hook kernel32 ExitProcess inline as well.
hook::InlineHook g_inline_exit_hook;
bool g_inline_exit_installed = false;

bool InstallInlineExitHook()
{
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_inline_exit_installed)
        return true;
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32)
        return false;
    void *target = (void *)GetProcAddress(k32, "ExitProcess");
    if (!target)
        return false;
    if (hook::Install(target, (void *)&Hook_ExitProcess, (void **)&g_orig_ExitProcess, g_inline_exit_hook))
    {
        g_inline_exit_installed = true;
        return true;
    }
    return false;
}

void UninstallInlineExitHook()
{
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_inline_exit_installed)
    {
        hook::Remove(g_inline_exit_hook);
        g_inline_exit_installed = false;
    }
}

void SetSuppressAll(bool suppress_all)
{
    g_suppress_all.store(suppress_all, std::memory_order_relaxed);
}

bool GetSuppressAll()
{
    return g_suppress_all.load(std::memory_order_relaxed);
}

void SetRenderGui(bool render_gui)
{
    g_render_gui.store(render_gui, std::memory_order_relaxed);
}

bool GetRenderGui()
{
    return g_render_gui.load(std::memory_order_relaxed);
}

bool WasShowSuppressed(HWND hwnd)
{
    if (!hwnd)
        return false;
    std::lock_guard<std::mutex> lock(g_wnd_mu);
    for (const auto &w : g_tracked_windows)
    {
        if (w.hwnd == hwnd)
            return w.suppressed_show;
    }
    return false;
}

bool GetCachedWindowText(HWND hwnd, std::wstring &out)
{
    out.clear();
    if (!hwnd)
        return false;
    std::lock_guard<std::mutex> lock(g_wnd_mu);
    auto it = g_cached_texts.find(hwnd);
    if (it == g_cached_texts.end())
        return false;
    out = it->second;
    return true;
}

std::vector<TrackedWindow> SnapshotTrackedWindows()
{
    std::lock_guard<std::mutex> lock(g_wnd_mu);
    PruneDeadWindowsLocked();
    return g_tracked_windows;
}

namespace {
struct RenderOverrideGuard {
    RenderOverrideGuard() { ++tls_in_render_override; }
    ~RenderOverrideGuard() { --tls_in_render_override; }
};
} // namespace

bool RenderWindow(HWND hwnd, bool visible)
{
    std::vector<std::pair<HWND, int>> targets;
    if (hwnd)
    {
        if (!IsWindow(hwnd))
            return false;
        int show_cmd = SW_SHOWNOACTIVATE;
        {
            std::lock_guard<std::mutex> lock(g_wnd_mu);
            for (const auto &w : g_tracked_windows)
            {
                if (w.hwnd == hwnd && w.last_show_cmd > 0)
                {
                    show_cmd = w.last_show_cmd;
                    break;
                }
            }
        }
        targets.emplace_back(hwnd, show_cmd);
    }
    else
    {
        {
            std::lock_guard<std::mutex> lock(g_wnd_mu);
            PruneDeadWindowsLocked();
            for (const auto &w : g_tracked_windows)
                targets.emplace_back(w.hwnd, w.last_show_cmd > 0 ? w.last_show_cmd : SW_SHOWNOACTIVATE);
        }
        if (targets.empty())
        {
            struct FallbackEnumCtx {
                DWORD pid = 0;
                std::vector<std::pair<HWND, int>> *out = nullptr;
            } ectx{GetCurrentProcessId(), &targets};
            EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
                auto *c = (FallbackEnumCtx *)lp;
                DWORD wpid = 0;
                GetWindowThreadProcessId(hw, &wpid);
                if (wpid != c->pid)
                    return TRUE;
                if (GetWindowLongPtrW(hw, GWL_STYLE) & WS_CHILD)
                    return TRUE;
                wchar_t cls[128]{};
                GetClassNameW(hw, cls, _countof(cls));
                if (!IsIgnoredSystemWindowClass(cls))
                    c->out->emplace_back(hw, SW_SHOWNOACTIVATE);
                return TRUE;
            }, (LPARAM)&ectx);
        }
    }
    if (targets.empty())
        return false;

    RenderOverrideGuard guard;
    ShowWindowAsyncFn sw_async = g_orig_ShowWindowAsync;
    if (!sw_async)
    {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        if (u32)
            sw_async = (ShowWindowAsyncFn)GetProcAddress(u32, "ShowWindowAsync");
    }
    ShowWindowFn sw_sync = g_orig_ShowWindow ? g_orig_ShowWindow : &ShowWindow;

    bool any = false;
    for (const auto &pair : targets)
    {
        HWND h = pair.first;
        if (!IsWindow(h))
            continue;
        int cmd = visible ? pair.second : SW_HIDE;
        if (sw_async)
        {
            if (sw_async(h, cmd))
            {
                SendMessageTimeoutW(h, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 50, nullptr);
                any = true;
                if (visible)
                    ClearSuppressedFlag(h);
            }
        }
        else
        {
            sw_sync(h, cmd);
            any = true;
            if (visible)
                ClearSuppressedFlag(h);
        }
    }
    return any;
}

} // namespace iat_shield
