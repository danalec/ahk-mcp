// In-process KeyHistory recorder, WH_KEYBOARD_LL/WH_MOUSE_LL + RegisterHotKey
// proxy/virtualizer, live hook toggle/reclaim, and synthetic key dispatcher.

#pragma once

#include "../common/json.h"
#include <windows.h>
#include <cstdint>
#include <string>

namespace key_tracker {

// Installs IAT hooks on the main EXE (and AutoHotkey*.dll) and initializes the ring buffer.
bool Install(HMODULE agent_module, bool block_hooks);

// Installs inline trampolines directly on user32.dll exports (for .NET P/Invoke targets
// like Keysharp that bypass the PE IAT) and initializes the ring buffer.
bool InstallInlineUser32Hooks(HMODULE agent_module, bool block_hooks);

// Helpers for passive low-level observer hooks (e.g. Keysharp observer thread) so they
// call the unhooked OS API and feed into the unified ring buffer without double-recording.
HHOOK CallOriginalSetWindowsHookExW(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD tid);
BOOL CallOriginalUnhookWindowsHookEx(HHOOK hhk);
void RecordObservedKey(uint32_t vk, uint32_t sc, DWORD flags, bool is_down);
bool HasKeyboardHook();

// Registers an optional main-thread callback runner for non-AHK runtimes (e.g. Keysharp).
// When null, falls back to inspector::RunOnMainThread.
typedef bool (*MainThreadRunnerFn)(void (*fn)(void *), void *ctx, DWORD timeout_ms);
void SetMainThreadRunner(MainThreadRunnerFn runner);

// Unhooks proxy hooks and restores all patched IAT slots cleanly.
// When restore_orig_hooks is true (live debug_detach), restores original WH_KEYBOARD_LL/WH_MOUSE_LL callbacks.
void Uninstall(bool restore_orig_hooks = false);

void SetBlockHooks(bool block);
bool GetBlockHooks();
bool HasActivity();
void ClearHistory();

json::Value ReadHistoryJson(uint64_t since_seq, size_t max_events,
                            const std::string &filter_key,
                            const std::string &filter_type);
json::Value ListHotkeysJson();
json::Value ListHooksJson();

// Executes hook enable/disable/reclaim synchronously or deferred for DBGp pause safepoint.
json::Value ToggleHooks(bool enable, bool reclaim_top, bool defer);

// Dispatches WM_HOTKEY, KBDLLHOOKSTRUCT, or WM_KEYDOWN into the target AHK runtime.
json::Value DispatchKey(const std::string &key_spec, uint32_t vk_override,
                      const std::string &modifiers_spec, const std::string &event_mode,
                      bool defer, const std::string &source_mode = "auto");

// Collects a deferred ToggleHooks or DispatchKey safepoint result by ticket.
bool CollectDeferred(int64_t ticket, json::Value &out_val);

} // namespace key_tracker
