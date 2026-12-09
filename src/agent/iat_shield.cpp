// Synchronous Win32 dialog interception via PE IAT hooking.

#include "iat_shield.h"

#include <commctrl.h>
#include <tlhelp32.h>
#include <mutex>
#include <vector>

namespace iat_shield {

namespace {

struct IatBackup {
    void **slot = nullptr;
    void *original = nullptr;
};

std::mutex g_mu;
std::vector<IatBackup> g_backups;
bool g_installed = false;
bool g_suppress_all = true;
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

MessageBoxWFn g_orig_MessageBoxW = nullptr;
MessageBoxAFn g_orig_MessageBoxA = nullptr;
MessageBoxExWFn g_orig_MessageBoxExW = nullptr;
MessageBoxExAFn g_orig_MessageBoxExA = nullptr;
DialogBoxParamWFn g_orig_DialogBoxParamW = nullptr;
DialogBoxParamAFn g_orig_DialogBoxParamA = nullptr;
DialogBoxIndirectParamWFn g_orig_DialogBoxIndirectParamW = nullptr;
DialogBoxIndirectParamAFn g_orig_DialogBoxIndirectParamA = nullptr;
TaskDialogIndirectFn g_orig_TaskDialogIndirect = nullptr;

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
    if (is_interp || g_suppress_all)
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
    if (is_interp || g_suppress_all)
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
    if (is_interp || g_suppress_all)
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
    if (is_interp || g_suppress_all)
    {
        int btn = ChooseMessageBoxButton(uType);
        EmitDialog(title, msg, is_interp, btn);
        return btn;
    }
    return g_orig_MessageBoxExA ? g_orig_MessageBoxExA(hWnd, lpText, lpCaption, uType, wLangId) : IDOK;
}

struct DlgProxyFrame {
    DLGPROC orig_proc = nullptr;
    LPARAM orig_lparam = 0;
    bool intercepted = false;
};

thread_local std::vector<DlgProxyFrame> tls_dlg_frames;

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
    DlgProxyFrame &frame = tls_dlg_frames.back();

    if (msg == WM_INITDIALOG)
    {
        INT_PTR orig_ret = frame.orig_proc ? frame.orig_proc(hDlg, msg, wp, frame.orig_lparam) : TRUE;

        DlgScan scan;
        EnumChildWindows(hDlg, EnumDlgChildProc, (LPARAM)&scan);
        if (scan.longest_text.empty())
            scan.longest_text = ReadControlText(hDlg);
        std::wstring title = ReadControlText(hDlg);

        bool is_interp = LooksLikeInterpreterMessage(scan.longest_text);
        if (is_interp || g_suppress_all)
        {
            int btn = scan.best_btn_id ? scan.best_btn_id : (scan.fallback_btn_id ? scan.fallback_btn_id : IDCANCEL);
            EmitDialog(title, scan.longest_text, is_interp, btn);
            frame.intercepted = true;
            EndDialog(hDlg, (INT_PTR)btn);
            return FALSE;
        }
        return orig_ret;
    }

    if (msg == WM_WINDOWPOSCHANGING && frame.intercepted && lp)
    {
        WINDOWPOS *pos = (WINDOWPOS *)lp;
        pos->flags &= ~SWP_SHOWWINDOW;
    }

    if (frame.orig_proc)
        return frame.orig_proc(hDlg, msg, wp, lp);
    return FALSE;
}

INT_PTR WINAPI Hook_DialogBoxParamW(HINSTANCE hInst, LPCWSTR lpTemplate, HWND hParent,
                                     DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    if (!g_orig_DialogBoxParamW)
        return -1;
    tls_dlg_frames.push_back(DlgProxyFrame{lpDialogFunc, dwInitParam, false});
    INT_PTR res = g_orig_DialogBoxParamW(hInst, lpTemplate, hParent, ProxyDlgProc, dwInitParam);
    tls_dlg_frames.pop_back();
    return res;
}

INT_PTR WINAPI Hook_DialogBoxParamA(HINSTANCE hInst, LPCSTR lpTemplate, HWND hParent,
                                     DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    if (!g_orig_DialogBoxParamA)
        return -1;
    tls_dlg_frames.push_back(DlgProxyFrame{lpDialogFunc, dwInitParam, false});
    INT_PTR res = g_orig_DialogBoxParamA(hInst, lpTemplate, hParent, ProxyDlgProc, dwInitParam);
    tls_dlg_frames.pop_back();
    return res;
}

INT_PTR WINAPI Hook_DialogBoxIndirectParamW(HINSTANCE hInst, LPCDLGTEMPLATEW hTemplate, HWND hParent,
                                             DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    if (!g_orig_DialogBoxIndirectParamW)
        return -1;
    tls_dlg_frames.push_back(DlgProxyFrame{lpDialogFunc, dwInitParam, false});
    INT_PTR res = g_orig_DialogBoxIndirectParamW(hInst, hTemplate, hParent, ProxyDlgProc, dwInitParam);
    tls_dlg_frames.pop_back();
    return res;
}

INT_PTR WINAPI Hook_DialogBoxIndirectParamA(HINSTANCE hInst, LPCDLGTEMPLATEA hTemplate, HWND hParent,
                                             DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
    if (!g_orig_DialogBoxIndirectParamA)
        return -1;
    tls_dlg_frames.push_back(DlgProxyFrame{lpDialogFunc, dwInitParam, false});
    INT_PTR res = g_orig_DialogBoxIndirectParamA(hInst, hTemplate, hParent, ProxyDlgProc, dwInitParam);
    tls_dlg_frames.pop_back();
    return res;
}

HRESULT WINAPI Hook_TaskDialogIndirect(const TASKDIALOGCONFIG *pTaskConfig, int *pnButton,
                                       int *pnRadioButton, BOOL *pfVerificationFlagChecked)
{
    if (pTaskConfig)
    {
        std::wstring msg = pTaskConfig->pszContent ? pTaskConfig->pszContent : L"";
        if (pTaskConfig->pszMainInstruction)
        {
            if (!msg.empty())
                msg = std::wstring(pTaskConfig->pszMainInstruction) + L"\n" + msg;
            else
                msg = pTaskConfig->pszMainInstruction;
        }
        std::wstring title = pTaskConfig->pszWindowTitle ? pTaskConfig->pszWindowTitle : L"";
        bool is_interp = LooksLikeInterpreterMessage(msg);
        if (is_interp || g_suppress_all)
        {
            int btn = IDOK;
            if (pTaskConfig->dwCommonButtons & TDCBF_YES_BUTTON)
                btn = IDYES;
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
        bool is_kernel32 = _stricmp(dll, "kernel32.dll") == 0;
        bool is_crt = (_strnicmp(dll, "api-ms-win-crt-runtime-", 23) == 0 ||
                       _strnicmp(dll, "ucrtbase", 8) == 0 ||
                       _strnicmp(dll, "msvcr", 5) == 0);
        if (!is_user32 && !is_comctl && !is_kernel32 && !is_crt)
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
            }
            else if (is_comctl)
            {
                if (strcmp(fn, "TaskDialogIndirect") == 0)
                    PatchSlot(slot, (void *)&Hook_TaskDialogIndirect, (void **)&g_orig_TaskDialogIndirect);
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

bool Install(bool suppress_all_dialogs, DialogCallback cb, void *ctx,
             ExitCallback exit_cb, void *exit_ctx)
{
    std::lock_guard<std::mutex> lock(g_mu);
    g_suppress_all = suppress_all_dialogs;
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
    g_installed = false;
    g_cb = nullptr;
    g_cb_ctx = nullptr;
    g_exit_cb = nullptr;
    g_exit_ctx = nullptr;
}

void SetSuppressAll(bool suppress_all)
{
    std::lock_guard<std::mutex> lock(g_mu);
    g_suppress_all = suppress_all;
}

} // namespace iat_shield
