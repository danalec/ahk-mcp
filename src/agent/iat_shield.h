// Synchronous Win32 dialog interception & memory-only GUI control via PE IAT hooking.
// Captures interpreter error/warning dialogs, MsgBox, DialogBox, TaskDialog, FileSelect,
// and suppresses top-level GUI rendering until explicitly requested via RenderWindow().

#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace iat_shield {

struct DialogEvent {
    std::wstring title;
    std::wstring message;
    bool is_interpreter = false;
    int chosen_button = 0;
};

struct TrackedWindow {
    HWND hwnd = nullptr;
    std::wstring cls;
    std::wstring title;
    bool suppressed_show = false;
    int last_show_cmd = 0;
};

using DialogCallback = void (*)(const DialogEvent &ev, void *ctx);
using ExitCallback = void (*)(UINT exit_code, void *ctx);

bool Install(bool suppress_all_dialogs, bool render_gui, DialogCallback cb, void *ctx,
             ExitCallback exit_cb = nullptr, void *exit_ctx = nullptr);
void Uninstall();

// Inline user32/kernel32 detours for .NET targets (Keysharp) whose P/Invoke bypasses the IAT.
bool InstallInlineUser32Hooks();
void UninstallInlineUser32Hooks();
bool InstallInlineExitHook();
void UninstallInlineExitHook();

void SetSuppressAll(bool suppress_all);
bool GetSuppressAll();
void SetRenderGui(bool render_gui);
bool GetRenderGui();

bool RenderWindow(HWND hwnd, bool visible);
bool WasShowSuppressed(HWND hwnd);
bool GetCachedWindowText(HWND hwnd, std::wstring &out);
std::vector<TrackedWindow> SnapshotTrackedWindows();

bool LooksLikeInterpreterMessage(const std::wstring &message);

} // namespace iat_shield
