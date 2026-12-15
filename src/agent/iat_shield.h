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

// Installs IAT hooks on the main module (and any AutoHotkey*.dll modules).
bool Install(bool suppress_all_dialogs, bool render_gui, DialogCallback cb, void *ctx,
             ExitCallback exit_cb = nullptr, void *exit_ctx = nullptr);

// Restores all patched IAT entries (for clean live detach).
void Uninstall();

// Inline-trampoline dialog hooks on the real user32 MessageBox functions, for .NET
// targets whose P/Invoke calls bypass the PE IAT (Keysharp). Reuses the IAT detours.
bool InstallInlineUser32Hooks();
void UninstallInlineUser32Hooks();

// Inline kernel32 ExitProcess hook so the exit flush fires for .NET P/Invoke exits.
bool InstallInlineExitHook();
void UninstallInlineExitHook();

// Updates headless suppression & GUI render modes at runtime.
void SetSuppressAll(bool suppress_all);
bool GetSuppressAll();
void SetRenderGui(bool render_gui);
bool GetRenderGui();

// Renders or hides a previously tracked top-level GUI window (nullptr = all tracked script GUIs).
bool RenderWindow(HWND hwnd, bool visible);
bool WasShowSuppressed(HWND hwnd);
bool GetCachedWindowText(HWND hwnd, std::wstring &out);
std::vector<TrackedWindow> SnapshotTrackedWindows();

// True if `message` looks like an AutoHotkey interpreter error/warning/prompt.
bool LooksLikeInterpreterMessage(const std::wstring &message);

} // namespace iat_shield
