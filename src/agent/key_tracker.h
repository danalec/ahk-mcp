// In-process KeyHistory recorder, WH_KEYBOARD_LL/WH_MOUSE_LL + RegisterHotKey
// proxy/virtualizer, live hook toggle/reclaim, and synthetic key dispatcher.

#pragma once

#include "../common/json.h"
#include <windows.h>
#include <cstdint>
#include <string>

namespace key_tracker {

bool Install(HMODULE agent_module, bool block_hooks);
// Inline user32 trampolines for .NET P/Invoke targets (Keysharp) that bypass the IAT.
bool InstallInlineUser32Hooks(HMODULE agent_module, bool block_hooks);

// Helpers for passive observer hooks so they call unhooked OS APIs without double-recording.
HHOOK CallOriginalSetWindowsHookExW(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD tid);
BOOL CallOriginalUnhookWindowsHookEx(HHOOK hhk);
void RecordObservedKey(uint32_t vk, uint32_t sc, DWORD flags, bool is_down);
bool HasKeyboardHook();

// Optional main-thread runner for non-AHK runtimes; falls back to inspector::RunOnMainThread.
typedef bool (*MainThreadRunnerFn)(void (*fn)(void *), void *ctx, DWORD timeout_ms);
void SetMainThreadRunner(MainThreadRunnerFn runner);

// When restore_orig_hooks is true (live debug_detach), restores original LL hook callbacks.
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

json::Value ToggleHooks(bool enable, bool reclaim_top, bool defer);
json::Value DispatchKey(const std::string &key_spec, uint32_t vk_override,
                      const std::string &modifiers_spec, const std::string &event_mode,
                      bool defer, const std::string &source_mode = "auto");
bool CollectDeferred(int64_t ticket, json::Value &out_val);

} // namespace key_tracker
