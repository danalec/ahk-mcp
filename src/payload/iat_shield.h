// Synchronous Win32 dialog interception via PE IAT hooking.
// Captures interpreter error/warning dialogs (and optionally all script dialogs)
// before any HWND is displayed, returning the continuation button ID cleanly.

#pragma once

#include <windows.h>
#include <string>

namespace iat_shield {

struct DialogEvent {
    std::wstring title;
    std::wstring message;
    bool is_interpreter = false;
    int chosen_button = 0;
};

using DialogCallback = void (*)(const DialogEvent &ev, void *ctx);
using ExitCallback = void (*)(UINT exit_code, void *ctx);

// Installs IAT hooks on the main module (and any AutoHotkey*.dll modules).
bool Install(bool suppress_all_dialogs, DialogCallback cb, void *ctx,
             ExitCallback exit_cb = nullptr, void *exit_ctx = nullptr);

// Restores all patched IAT entries (for clean live detach).
void Uninstall();

// Updates headless suppression mode at runtime.
void SetSuppressAll(bool suppress_all);

// True if `message` looks like an AutoHotkey interpreter error/warning/prompt.
bool LooksLikeInterpreterMessage(const std::wstring &message);

} // namespace iat_shield
